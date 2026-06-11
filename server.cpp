#include <iostream>
#include <thread>
#include <vector>
#include <set>
#include <mutex>
#include <stack>
#include <stdexcept>
#include <functional>
#include <boost/asio.hpp>

using boost::asio::ip::tcp;

// ─────────────────────────────────────
// MemoryPool: 고정 크기 블록 재사용
// ─────────────────────────────────────
class MemoryPool {
public:
    MemoryPool(std::size_t block_size, std::size_t block_count)
        : block_size_(block_size)
        , storage_(block_size * block_count)
    {
        for (std::size_t i = 0; i < block_count; i++) {
            free_list_.push(storage_.data() + i * block_size);
        }
    }

    void* allocate() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (free_list_.empty()) {
            throw std::bad_alloc();
        }
        auto ptr = free_list_.top();
        free_list_.pop();
        return ptr;
    }

    void deallocate(void* ptr) {
        std::lock_guard<std::mutex> lock(mutex_);
        free_list_.push(ptr);
    }

private:
    std::size_t block_size_;
    std::vector<char> storage_;
    std::stack<void*> free_list_;
    std::mutex mutex_;
};

// ─────────────────────────────────────
// Session: 클라이언트 1명 담당
// ─────────────────────────────────────
class Session : public std::enable_shared_from_this<Session> {
public:
    using CloseCallback = std::function<void(std::shared_ptr<Session>)>;

    static constexpr std::size_t MAX_SESSIONS = 100;

    /*
        new Session() 호출 시 C++이 자동으로 sizeof(Session) 값을 size에 넣어서 호출해줘요.
        근데 이 코드에서는 풀에서 꺼내쓰니까 size 파라미터를 무시하고 있어요.

        >> Java 비유
            Java의 int 는 항상 32비트인데,
            C++의 int 는 플랫폼마다 크기가 달라요.
            std::size_t는 "이 플랫폼에서 메모리 크기 표현에 딱 맞는 타입" 을 보장해줘요.

            플랫폼    std::size_t
            32비트    4바이트 (uint32)
            64비트    8바이트 (uint64)
     */
    static void* operator new(std::size_t) {
        //                        ↑ "몇 바이트 할당할지" 전달받는 파라미터
        return pool_.allocate();
    }

    static void operator delete(void* ptr) noexcept {
        pool_.deallocate(ptr);
    }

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
            std::cout << "[세션] 클라이언트 연결 종료" << std::endl;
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
                        if (ec == boost::asio::error::eof) {
                            std::cout << "[서버] 클라이언트 정상 종료" << std::endl;
                        } else if (ec == boost::asio::error::operation_aborted) {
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

    static MemoryPool pool_;
};

MemoryPool Session::pool_{sizeof(Session), Session::MAX_SESSIONS};

// ─────────────────────────────────────
// Server: 연결만 받고 Session에 위임
// ─────────────────────────────────────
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
                    //     using CloseCallback = std::function<void(std::shared_ptr<Session>)>;
                    auto session = std::shared_ptr<Session>(new Session(
                        std::move(socket), io_,
                        [weak_self](std::shared_ptr<Session> s) {
                            if (auto self = weak_self.lock()) {
                                self->remove_session(s);
                            }
                        }
                    ));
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
    auto work = boost::asio::make_work_guard(io);

    auto server = std::make_shared<Server>(io, 8080);
    server->start();
    std::cout << "[서버] 시작: localhost:8080" << std::endl;

    boost::asio::signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&io, &work, server](auto, auto) {
        std::cout << "\n[서버] 종료 중..." << std::endl;
        server->stop_all();
        work.reset();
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
