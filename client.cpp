#include <iostream>
#include <string>
#include <boost/asio.hpp>

using boost::asio::ip::tcp;

int main() {
    boost::asio::io_context io;

    // 서버 연결
    tcp::socket socket(io);
    tcp::resolver resolver(io);
    boost::asio::connect(socket,
        resolver.resolve("localhost", "8080")
    );

    std::cout << "[클라이언트] 서버 연결 성공!" << std::endl;

    while (true) {
        // 메시지 입력
        std::string message;
        std::cout << "[클라이언트] 보낼 메시지: ";
        std::getline(std::cin, message);

        if (message == "quit") break;

        // 서버로 전송
        boost::asio::write(socket,
            boost::asio::buffer(message)
        );

        // 서버 응답 수신
        char reply[1024];
        std::size_t length = socket.read_some(
            boost::asio::buffer(reply)
        );

        std::cout << "[클라이언트] 수신: "
                  << std::string(reply, length) << std::endl;
    }

    return 0;
}//
// Created by jinsu.kim on 26. 6. 8..
//
