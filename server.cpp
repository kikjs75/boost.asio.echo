#include <iostream>
#include <thread>
#include <vector>
#include <set>
#include <mutex>
#include <functional>
#include <boost/asio.hpp>

using boost::asio::ip::tcp;

// ─────────────────────────────────────
// Session: 클라이언트 1명 담당
// ─────────────────────────────────────
class Session : public std::enable_shared_from_this<Session> {
public:
    using CloseCallback = std::function<void(std::shared_ptr<Session>)>;

    Session(tcp::socket socket, boost::asio::io_context& io, CloseCallback on_close)
        : socket_(std::move(socket))
        , strand_(boost::asio::make_strand(io))
        , on_close_(std::move(on_close))
    {}

    void start() {
        do_read();
    }

    void stop() {
        boost::asio::post(strand_, [self = shared_from_this()]() {
            self->socket_.cancel();
            self->socket_.close();
            std::cout << "[서버] 안전한 종료" << std::endl;
        });
    }

private:
    void do_read() {
        auto self = shared_from_this();

        socket_.async_read_some(
            boost::asio::buffer(data_, max_length),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, std::size_t length) {
                    if (!ec) {
                        std::cout << "[서버] 수신: "
                                  << std::string(data_, length) << std::endl;
                        do_write(length);
                    } else {
                        // [개선 2] 에러 종류 구분
                        if (ec == boost::asio::error::eof) {
                            std::cout << "[서버] 클라이언트 정상 종료" << std::endl;
                        } else if (ec == boost::asio::error::operation_aborted) {
                            // stop()에서 cancel() 호출로 인한 취소 → 이미 처리 중
                            return;
                        } else {
                            std::cout << "[서버] read 에러: " << ec.message() << std::endl;
                        }
                        if (on_close_) on_close_(self);
                    }
                }
            )
        );
    }

    void do_write(std::size_t length) {
        auto self = shared_from_this();

        boost::asio::async_write(
            socket_,
            boost::asio::buffer(data_, length),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, std::size_t) {
                    if (!ec) {
                        do_read();
                    } else {
                        // [개선 1] 에러 시 on_close_ 호출로 세션 목록에서 제거
                        if (ec == boost::asio::error::operation_aborted) {
                            return;
                        }
                        std::cout << "[서버] write 에러: " << ec.message() << std::endl;
                        if (on_close_) on_close_(self);
                    }
                }
            )
        );
    }

    tcp::socket socket_;
    boost::asio::strand<boost::asio::io_context::executor_type> strand_;
    CloseCallback on_close_;
    static const int max_length = 1024;
    char data_[max_length];
};

// ─────────────────────────────────────
// Server: 연결만 받고 Session에 위임
// ─────────────────────────────────────
// [개선 3] enable_shared_from_this 추가 → weak_ptr 캡처 가능
class Server : public std::enable_shared_from_this<Server> {
public:
    Server(boost::asio::io_context& io, short port)
        : io_(io)
        , acceptor_(io, tcp::endpoint(tcp::v4(), port))
    {}

    void start() {
        start_accept();
    }

    void stop_all() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& s : sessions_) {
            s->stop();
        }
        sessions_.clear();
    }

private:
    void start_accept() {
        acceptor_.async_accept(
            [this, weak_self = weak_from_this()](boost::system::error_code ec, tcp::socket socket) {
                if (!ec) {
                    std::cout << "[서버] 새 클라이언트 연결!" << std::endl;

                    auto session = std::make_shared<Session>(
                        std::move(socket), io_,
                        // [개선 3] raw this 대신 weak_ptr 캡처 → 댕글링 포인터 방지
                        [weak_self](std::shared_ptr<Session> s) {
                            if (auto self = weak_self.lock()) {
                                self->remove_session(s);
                            }
                        }
                    );
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        sessions_.insert(session);
                    }
                    session->start();
                }
                start_accept();
            }
        );
    }

    void remove_session(std::shared_ptr<Session> s) {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_.erase(s);
    }

    boost::asio::io_context& io_;
    tcp::acceptor acceptor_;
    std::set<std::shared_ptr<Session>> sessions_;
    std::mutex mutex_;
};

// ─────────────────────────────────────
// main: 멀티코어 활용
// ─────────────────────────────────────
int main() {
    boost::asio::io_context io;

    // [개선 3] shared_ptr로 생성해야 weak_from_this() 동작
    auto server = std::make_shared<Server>(io, 8080);
    server->start();
    std::cout << "[서버] 시작: localhost:8080" << std::endl;

    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&io, server](auto, auto) {
        std::cout << "\n[서버] 종료 중..." << std::endl;
        server->stop_all();
        io.stop();
    });

    int thread_count = std::thread::hardware_concurrency();
    std::cout << "[서버] 스레드 수: " << thread_count << std::endl;

    std::vector<std::thread> threads;
    for (int i = 0; i < thread_count; i++) {
        threads.emplace_back([&io]() {
            io.run();
        });
    }

    for (auto& t : threads) {
        t.join();
    }

    std::cout << "[서버] 종료 완료" << std::endl;
    return 0;
}
