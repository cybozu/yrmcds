#include <cybozu/dynbuf.hpp>
#include <cybozu/reactor.hpp>
#include <cybozu/signal.hpp>
#include <cybozu/tcp.hpp>
#include <cybozu/test.hpp>

#include <arpa/inet.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>

namespace {

const std::uint16_t PORT = 11217;

// Large enough to exceed the kernel socket buffers on loopback,
// so that a part of the response remains pending in tcp_socket.
const std::size_t RESPONSE_SIZE = 32 << 20;

// Sends a large response when it receives any data.
// For simplicity, this calls `receive` and `send` in the reactor thread.
// This is safe here because `send` never blocks while nothing is pending.
struct echo_large_socket : public cybozu::tcp_socket {
    explicit echo_large_socket(int s): cybozu::tcp_socket(s) {}

    virtual bool on_readable(int) override {
        cybozu::dynbuf buf(0);
        while( true ) {
            auto res = receive(buf, 4096);
            if( res == recv_result::OK ) {
                if( ! m_responded ) {
                    m_responded = true;
                    std::vector<char> data(RESPONSE_SIZE, 'x');
                    send(data.data(), data.size());
                }
                buf.reset();
                continue;
            }
            // AGAIN, NONE, or RESET.  `receive` handles invalidation.
            return true;
        }
    }

    bool m_responded = false;
};

void run_server() {
    cybozu::reactor r;

    auto sh = cybozu::signal_setup({SIGTERM});
    sh->set_handler([](const struct signalfd_siginfo&, cybozu::reactor& r) {
        r.quit();
    });
    r.add_resource(std::move(sh), cybozu::reactor::EVENT_IN);

    auto on_accept = [](int s, const cybozu::ip_address) {
        return std::unique_ptr<cybozu::tcp_socket>(new echo_large_socket(s));
    };
    r.add_resource(
        std::unique_ptr<cybozu::resource>(
            new cybozu::tcp_server_socket(nullptr, PORT, on_accept, false)
        ),
        cybozu::reactor::EVENT_IN);

    r.run([](cybozu::reactor&){});
}

} // anonymous namespace

// A client that half-closes the connection right after sending a request
// must still receive the full response.
AUTOTEST(half_close_receives_full_response) {
    pid_t pid = ::fork();
    if( pid == 0 ) {
        run_server();
        ::_exit(0);
    }

    ::sleep(1); // wait for server to start

    int sockfd = ::socket(AF_INET, SOCK_STREAM, 0);
    cybozu_assert( sockfd >= 0 );
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    ::inet_aton("127.0.0.1", &addr.sin_addr);
    addr.sin_port = ::htons(PORT);
    if( ::connect(sockfd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ) {
        std::cout << "connect: " << std::strerror(errno) << "\n";
        cybozu_fail("failed to connect");
        ::kill(pid, SIGKILL);
        ::waitpid(pid, nullptr, 0);
        return;
    }

    cybozu_assert( ::send(sockfd, "x", 1, 0) == 1 );
    cybozu_assert( ::shutdown(sockfd, SHUT_WR) == 0 );

    // Let the server see EOF while a part of the response is still pending.
    ::sleep(1);

    std::size_t total = 0;
    int last_errno = 0;
    char rbuf[65536];
    while( true ) {
        ssize_t n = ::recv(sockfd, rbuf, sizeof(rbuf), 0);
        if( n == -1 ) {
            if( errno == EINTR ) continue;
            last_errno = errno;
            break;
        }
        if( n == 0 ) break; // the server closed the connection
        total += n;
    }
    ::close(sockfd);

    if( last_errno != 0 )
        std::cout << "recv: " << std::strerror(last_errno) << "\n";
    cybozu_assert( last_errno == 0 );
    cybozu_assert( total == RESPONSE_SIZE );

    ::kill(pid, SIGTERM);
    ::waitpid(pid, nullptr, 0);
}
