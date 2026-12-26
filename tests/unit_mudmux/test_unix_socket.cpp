#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifndef _WIN32
#include <gtest/gtest.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "mudmux/mudmux.h"
#include "mudmux/comm.h"
#include "mudmux/hooks.h"

namespace {

class SocketFd {
public:
    explicit SocketFd(int fd = -1) : fd_(fd) {}
    ~SocketFd() { reset(); }
    SocketFd(const SocketFd&) = delete;
    SocketFd& operator=(const SocketFd&) = delete;
    int get() const { return fd_; }
    void reset(int fd = -1) {
        if (fd_ >= 0)
            close(fd_);
        fd_ = fd;
    }
private:
    int fd_;
};

class ChildProcess {
public:
    explicit ChildProcess(pid_t pid) : pid_(pid) {}
    ~ChildProcess() {
        if (pid_ > 0) {
            kill(pid_, SIGKILL);
            waitpid(pid_, nullptr, 0);
        }
    }
    bool wait(int& status) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            const pid_t result = waitpid(pid_, &status, WNOHANG);
            if (result == pid_) {
                pid_ = -1;
                return true;
            }
            if (result < 0)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    }
private:
    pid_t pid_;
};

class IgnoreSigpipe {
public:
    IgnoreSigpipe() : previous_(std::signal(SIGPIPE, SIG_IGN)) {}
    ~IgnoreSigpipe() { std::signal(SIGPIPE, previous_); }
private:
    using Handler = void (*)(int);
    Handler previous_;
};

class UnixSocketTest : public ::testing::Test {
protected:
    void SetUp() override {
        char name[] = "/tmp/mudmux-uds-XXXXXX";
        char* result = mkdtemp(name);
        ASSERT_NE(result, nullptr);
        directory = result;
        path = directory + "/server.sock";
        const std::string probe_path = directory + "/probe.sock";
        SocketFd probe(socket(AF_UNIX, SOCK_STREAM, 0));
        ASSERT_GE(probe.get(), 0);
        sockaddr_un address {};
        address.sun_family = AF_UNIX;
        ASSERT_LT(probe_path.size(), sizeof(address.sun_path));
        std::strcpy(address.sun_path, probe_path.c_str());
        const int result_bind = bind(probe.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address));
        if (result_bind != 0 && errno == EPERM)
            GTEST_SKIP() << "Unix-domain socket bind is blocked by the test environment";
        ASSERT_EQ(result_bind, 0) << std::strerror(errno);
        probe.reset();
        ASSERT_EQ(unlink(probe_path.c_str()), 0);
    }
    void TearDown() override {
        if (!directory.empty()) {
            unlink(path.c_str());
            unlink((path + ".old").c_str());
            unlink((directory + "/occupied").c_str());
            unlink((directory + "/probe.sock").c_str());
            unlink((directory + "/certificate.pem").c_str());
            unlink((directory + "/key.pem").c_str());
            rmdir((directory + "/elsewhere").c_str());
            rmdir(directory.c_str());
        }
    }
    std::string directory;
    std::string path;
};

struct ServerContext {
    std::string entry;
    int disconnected_fd;
    bool tls;
    std::string change_directory;
};

int unix_connect_hook(void* context, int slot, void* data, size_t length) {
    auto& server = *static_cast<ServerContext*>(context);
    if (std::string(static_cast<char*>(data), length) != server.entry ||
        !comm_set_line_input(slot, false))
        _exit(20);
    if (!server.change_directory.empty() && chdir(server.change_directory.c_str()) != 0)
        _exit(24);
    if (server.tls)
        comm_enable_tls();
    comm_buffered_write(slot, "ready\n", 6);
    return 0;
}

int unix_inbound_hook(void*, int slot, void* data, size_t length) {
    const std::string message(static_cast<char*>(data), length);
    if (message == "stop") {
        mudmux_shutdown();
    } else {
        const std::string response = "echo:" + message + "\n";
        comm_buffered_write(slot, response.data(), response.size());
    }
    return 0;
}

int unix_disconnect_hook(void* context, int slot, void*, size_t) {
    auto& server = *static_cast<ServerContext*>(context);
    comm_buffered_write(slot, "bye\n", 4);
    const char notification = 'D';
    if (write(server.disconnected_fd, &notification, 1) != 1)
        _exit(21);
    return 0;
}

void run_server(const std::string& path, int disconnected_fd, bool tls = false, bool relative = false) {
    std::signal(SIGPIPE, SIG_DFL);
    alarm(15);
    const std::string directory = path.substr(0, path.find_last_of('/'));
    if (relative && chdir(directory.c_str()) != 0)
        _exit(25);
    ServerContext context{relative ? "unix://server.sock" : "unix://" + path,
                          disconnected_fd, tls, relative ? directory + "/elsewhere" : ""};
    const std::string config = "transport:\n  console: false\n  thread_pool: {size: " +
        std::string(tls ? "2" : "1") + "}\n  accept:\n    - '" + context.entry + "'\n";
    if (!mudmux_init(config.c_str()) ||
        (tls && !comm_ssl_init((directory + "/certificate.pem").c_str(),
                               (directory + "/key.pem").c_str())) ||
        !mudmux_register_hook(HOOK_CONNECT, unix_connect_hook) ||
        !mudmux_register_hook(HOOK_MESSAGE_INBOUND, unix_inbound_hook) ||
        !mudmux_register_hook(HOOK_DISCONNECT, unix_disconnect_hook))
        _exit(22);
    const int result = mudmux_run(&context);
    mudmux_deinit();
    _exit(result == EXIT_SUCCESS ? 0 : 23);
}

bool write_test_certificate(const std::string& directory) {
    using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using Certificate = std::unique_ptr<X509, decltype(&X509_free)>;
    using File = std::unique_ptr<FILE, decltype(&fclose)>;
    Key key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"), EVP_PKEY_free);
    Certificate cert(X509_new(), X509_free);
    if (!key || !cert || X509_set_version(cert.get(), 2) != 1 ||
        ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1) != 1 ||
        !X509_gmtime_adj(X509_get_notBefore(cert.get()), 0) ||
        !X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400) ||
        X509_set_pubkey(cert.get(), key.get()) != 1)
        return false;
    X509_NAME* name = X509_get_subject_name(cert.get());
    if (!name || X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>("mudmux-test"), -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert.get(), name) != 1 ||
        X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0)
        return false;
    File cert_file(fopen((directory + "/certificate.pem").c_str(), "w"), fclose);
    File key_file(fopen((directory + "/key.pem").c_str(), "w"), fclose);
    return cert_file && key_file &&
        PEM_write_X509(cert_file.get(), cert.get()) == 1 &&
        PEM_write_PrivateKey(key_file.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) == 1;
}

int connect_client(const std::string& path) {
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path))
        return -1;
    std::strcpy(address.sun_path, path.c_str());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    do {
        const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0)
            return -1;
        if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0)
            return fd;
        close(fd);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    return -1;
}

bool read_line(int fd, std::string& line) {
    line.clear();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline && line.size() < 1024) {
        pollfd event{fd, POLLIN, 0};
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0 || poll(&event, 1, static_cast<int>(remaining)) <= 0)
            return false;
        char c;
        if (read(fd, &c, 1) != 1)
            return false;
        if (c == '\n')
            return true;
        line += c;
    }
    return false;
}

bool read_tls_line(SSL* ssl, std::string& line) {
    line.clear();
    while (line.size() < 1024) {
        char c;
        if (SSL_read(ssl, &c, 1) != 1)
            return false;
        if (c == '\n')
            return true;
        line += c;
    }
    return false;
}

TEST_F(UnixSocketTest, ExchangesMessagesAndSurvivesDisconnectedPeer) {
    int notifications[2];
    ASSERT_EQ(pipe(notifications), 0);
    SocketFd read_notifications(notifications[0]);
    SocketFd write_notifications(notifications[1]);
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        read_notifications.reset();
        run_server(path, write_notifications.get());
    }
    ChildProcess server(pid);
    write_notifications.reset();
    IgnoreSigpipe ignore_sigpipe;

    SocketFd first(connect_client(path));
    ASSERT_GE(first.get(), 0);
    std::string line;
    ASSERT_TRUE(read_line(first.get(), line));
    EXPECT_EQ(line, "ready");
    SocketFd second(connect_client(path));
    ASSERT_GE(second.get(), 0);
    ASSERT_TRUE(read_line(second.get(), line));
    EXPECT_EQ(line, "ready");
    ASSERT_EQ(write(first.get(), "hello\n", 6), 6);
    ASSERT_TRUE(read_line(first.get(), line));
    EXPECT_EQ(line, "echo:hello");
    ASSERT_EQ(shutdown(first.get(), SHUT_RDWR), 0);
    first.reset();
    pollfd notification{read_notifications.get(), POLLIN, 0};
    ASSERT_GT(poll(&notification, 1, 5000), 0);
    char disconnected;
    ASSERT_EQ(read(read_notifications.get(), &disconnected, 1), 1);
    EXPECT_EQ(disconnected, 'D');
    ASSERT_EQ(write(second.get(), "again\n", 6), 6);
    ASSERT_TRUE(read_line(second.get(), line));
    EXPECT_EQ(line, "echo:again");
    ASSERT_EQ(write(second.get(), "stop\n", 5), 5);
    int status = 0;
    ASSERT_TRUE(server.wait(status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    EXPECT_EQ(access(path.c_str(), F_OK), -1);
}

TEST_F(UnixSocketTest, ExchangesTlsMessagesInRelaxedMode) {
    ASSERT_TRUE(write_test_certificate(directory));
    int notifications[2];
    ASSERT_EQ(pipe(notifications), 0);
    SocketFd read_notifications(notifications[0]);
    SocketFd write_notifications(notifications[1]);
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        read_notifications.reset();
        run_server(path, write_notifications.get(), true);
    }
    ChildProcess server(pid);
    write_notifications.reset();
    IgnoreSigpipe ignore_sigpipe;
    SocketFd client(connect_client(path));
    ASSERT_GE(client.get(), 0);
    timeval timeout{5, 0};
    ASSERT_EQ(setsockopt(client.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);
    ASSERT_EQ(setsockopt(client.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)), 0);
    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    ASSERT_TRUE(context);
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl(SSL_new(context.get()), SSL_free);
    ASSERT_TRUE(ssl);
    ASSERT_EQ(SSL_set_fd(ssl.get(), client.get()), 1);
    ASSERT_EQ(SSL_connect(ssl.get()), 1);
    std::string line;
    ASSERT_TRUE(read_tls_line(ssl.get(), line));
    ASSERT_EQ(line, "ready");
    ASSERT_EQ(SSL_write(ssl.get(), "hello\n", 6), 6);
    ASSERT_TRUE(read_tls_line(ssl.get(), line));
    ASSERT_EQ(line, "echo:hello");
    ASSERT_EQ(SSL_write(ssl.get(), "stop\n", 5), 5);
    int status = 0;
    ASSERT_TRUE(server.wait(status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    EXPECT_EQ(access(path.c_str(), F_OK), -1);
}

TEST_F(UnixSocketTest, StartupFailureRollsBackListenerWithoutReplacingExistingPath) {
    const std::string occupied = directory + "/occupied";
    std::ofstream(occupied) << "keep";
    const std::string config = "transport:\n  console: false\n  accept:\n    - 'unix://" + path +
        "'\n    - 'unix://" + occupied + "'\n";
    ASSERT_TRUE(mudmux_init(config.c_str()));
    EXPECT_EQ(mudmux_run(nullptr), EXIT_FAILURE);
    EXPECT_EQ(access(path.c_str(), F_OK), -1);
    std::ifstream input(occupied);
    std::string contents;
    input >> contents;
    EXPECT_EQ(contents, "keep");
    mudmux_deinit();
}

TEST_F(UnixSocketTest, StartupDoesNotReplaceStaleSocket) {
    SocketFd stale(socket(AF_UNIX, SOCK_STREAM, 0));
    ASSERT_GE(stale.get(), 0);
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    ASSERT_LT(path.size(), sizeof(address.sun_path));
    std::strcpy(address.sun_path, path.c_str());
    ASSERT_EQ(bind(stale.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    stale.reset();
    struct stat before {};
    ASSERT_EQ(lstat(path.c_str(), &before), 0);
    const std::string config = "transport:\n  console: false\n  accept:\n    - 'unix://" + path + "'\n";
    ASSERT_TRUE(mudmux_init(config.c_str()));
    EXPECT_EQ(mudmux_run(nullptr), EXIT_FAILURE);
    struct stat after {};
    ASSERT_EQ(lstat(path.c_str(), &after), 0);
    EXPECT_TRUE(S_ISSOCK(after.st_mode));
    EXPECT_EQ(after.st_dev, before.st_dev);
    EXPECT_EQ(after.st_ino, before.st_ino);
    mudmux_deinit();
}

TEST_F(UnixSocketTest, RelativeSocketPathIsRemovedAfterWorkingDirectoryChanges) {
    ASSERT_EQ(mkdir((directory + "/elsewhere").c_str(), 0700), 0);
    int notifications[2];
    ASSERT_EQ(pipe(notifications), 0);
    SocketFd read_notifications(notifications[0]);
    SocketFd write_notifications(notifications[1]);
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        read_notifications.reset();
        run_server(path, write_notifications.get(), false, true);
    }
    ChildProcess server(pid);
    write_notifications.reset();
    IgnoreSigpipe ignore_sigpipe;
    SocketFd client(connect_client(path));
    ASSERT_GE(client.get(), 0);
    std::string line;
    ASSERT_TRUE(read_line(client.get(), line));
    ASSERT_EQ(line, "ready");
    ASSERT_EQ(write(client.get(), "stop\n", 5), 5);
    int status = 0;
    ASSERT_TRUE(server.wait(status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    EXPECT_EQ(access(path.c_str(), F_OK), -1);
}

TEST_F(UnixSocketTest, ShutdownPreservesReplacementAtListenerPath) {
    int notifications[2];
    ASSERT_EQ(pipe(notifications), 0);
    SocketFd read_notifications(notifications[0]);
    SocketFd write_notifications(notifications[1]);
    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        read_notifications.reset();
        run_server(path, write_notifications.get());
    }
    ChildProcess server(pid);
    write_notifications.reset();
    IgnoreSigpipe ignore_sigpipe;
    SocketFd client(connect_client(path));
    ASSERT_GE(client.get(), 0);
    std::string line;
    ASSERT_TRUE(read_line(client.get(), line));
    ASSERT_EQ(line, "ready");
    ASSERT_EQ(rename(path.c_str(), (path + ".old").c_str()), 0);
    SocketFd replacement(socket(AF_UNIX, SOCK_STREAM, 0));
    ASSERT_GE(replacement.get(), 0);
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    ASSERT_LT(path.size(), sizeof(address.sun_path));
    std::strcpy(address.sun_path, path.c_str());
    ASSERT_EQ(bind(replacement.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
    struct stat before {};
    ASSERT_EQ(lstat(path.c_str(), &before), 0);
    ASSERT_EQ(write(client.get(), "stop\n", 5), 5);
    int status = 0;
    ASSERT_TRUE(server.wait(status));
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
    struct stat after {};
    ASSERT_EQ(lstat(path.c_str(), &after), 0);
    EXPECT_TRUE(S_ISSOCK(after.st_mode));
    EXPECT_EQ(after.st_dev, before.st_dev);
    EXPECT_EQ(after.st_ino, before.st_ino);
}

} // namespace
#endif
