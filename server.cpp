#include <iostream>
#include <thread>
#include <vector>
#include <boost/asio.hpp>

using boost::asio::ip::tcp;

// ─────────────────────────────────────
// Session: 클라이언트 1명 담당
// ─────────────────────────────────────
class Session : public std::enable_shared_from_this<Session> {
public:
    Session(tcp::socket socket, boost::asio::io_context& io)
        : socket_(std::move(socket))
        , strand_(boost::asio::make_strand(io))  // strand 생성
    {}

    void start() {
        do_read();  // 읽기 시작 (스스로 루프)
    }

    // 안전한 종료 패턴
    void stop() {
        boost::asio::post(strand_, [self = shared_from_this()]() {
            self->socket_.cancel();   // 대기 중인 작업 취소
            self->socket_.close();    // 소켓 닫기
            std::cout << "[서버] 안전한 종료" << std::endl;
        });
    }

private:
    void do_read() {
        auto self = shared_from_this();

        // strand 통해 비동기 읽기
        socket_.async_read_some(
            boost::asio::buffer(data_, max_length),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, std::size_t length) {
                    if (!ec) {
                        std::cout << "[서버] 수신: "
                                  << std::string(data_, length) << std::endl;
                        do_write(length);  // 받은 데이터 그대로 돌려줌
                    } else {
                        std::cout << "[서버] 연결 종료" << std::endl;
                    }
                }
            )
        );
    }

    void do_write(std::size_t length) {
        auto self = shared_from_this();

        // strand 통해 비동기 쓰기
        boost::asio::async_write(
            socket_,
            boost::asio::buffer(data_, length),
            boost::asio::bind_executor(strand_,
                [this, self](boost::system::error_code ec, std::size_t) {
                    if (!ec) {
                        do_read();  // 쓰기 완료 후 다시 읽기 대기
                    }
                }
            )
        );
    }

    tcp::socket socket_;
    boost::asio::strand<boost::asio::io_context::executor_type> strand_;
    static const int max_length = 1024;
    char data_[max_length];
};

// ─────────────────────────────────────
// Server: 연결만 받고 Session에 위임
// ─────────────────────────────────────
class Server {
public:
    Server(boost::asio::io_context& io, short port)
        : io_(io)
        , acceptor_(io, tcp::endpoint(tcp::v4(), port))
    {
        start_accept();  // 비동기 Accept 루프 시작
    }

private:
    void start_accept() {
        acceptor_.async_accept(
            [this](boost::system::error_code ec, tcp::socket socket) {
                if (!ec) {
                    std::cout << "[서버] 새 클라이언트 연결!" << std::endl;

                    // Session 생성 후 위임
                    auto session = std::make_shared<Session>(
                        std::move(socket), io_
                    );
                    session->start();
                }
                start_accept();  // 즉시 다음 연결 대기
            }
        );
    }

    boost::asio::io_context& io_;
    tcp::acceptor acceptor_;
};

// ─────────────────────────────────────
// main: 멀티코어 활용
// ─────────────────────────────────────
int main() {
    boost::asio::io_context io;

    Server server(io, 8080);
    std::cout << "[서버] 시작: localhost:8080" << std::endl;

    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&io](auto, auto) {
        std::cout << "\n[서버] 종료 중..." << std::endl;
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
}//
// Created by jinsu.kim on 26. 6. 8..
//
