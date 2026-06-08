# server.cpp 코드 개선 포인트

Chapter 7, 8 내용을 기반으로 현재 코드에서 발견된 문제점과 개선 방향을 정리합니다.

---

## 개선 1. `do_write` 에러 처리 누락

### 관련 챕터
Chapter 8 - 에러 전파 (비동기 작업 체인에서 에러를 전달하지 않으면 연쇄 폭발)

### 문제 설명

현재 서버의 비동기 작업 체인은 이렇게 생겼습니다:

```
do_read() → do_write() → do_read() → do_write() → ...
```

`do_read`에서 에러가 나면 `on_close_`를 호출해서 세션을 `sessions_` 목록에서 제거합니다.
그런데 `do_write`에서 에러가 나면 아무것도 안 합니다.

```cpp
// 현재 do_write 콜백
[this, self](boost::system::error_code ec, std::size_t) {
    if (!ec) {
        do_read();  // 정상이면 다음 읽기로 넘어감
    }
    // ❌ 에러 시 여기서 그냥 끝남
    //    on_close_ 호출 안 함
    //    sessions_에서 세션 제거 안 됨
}
```

### 어떤 일이 벌어지냐면

```
[상황] 클라이언트에게 데이터를 보내다가 네트워크 에러 발생

do_write 콜백 실행
    ↓
ec = 에러 있음
    ↓
if (!ec) → false → do_read() 호출 안 함  (여기까지는 맞음)
    ↓
그런데 on_close_도 호출 안 함
    ↓
sessions_에 이 세션의 shared_ptr이 그대로 남아있음
    ↓
클라이언트는 이미 끊겼는데 서버 메모리에는 좀비 세션이 남음 💥
    ↓
서버가 오래 실행될수록 좀비 세션 누적 → 메모리 누수
```

### 올바른 코드

```cpp
[this, self](boost::system::error_code ec, std::size_t) {
    if (!ec) {
        do_read();
    } else {
        // ✅ 에러 시 체인 종료 + 세션 제거
        std::cout << "[서버] write 실패: " << ec.message() << std::endl;
        if (on_close_) on_close_(self);
    }
}
```

---

## 개선 2. 에러 종류 미구분

### 관련 챕터
Chapter 8 - 유용한 에러 코드 (모든 에러가 나쁜 소식은 아님. 에러마다 다르게 대응해야 함)

### 문제 설명

현재 코드는 에러가 발생하면 종류에 상관없이 전부 동일하게 처리합니다:

```cpp
// 현재 do_read 콜백
} else {
    std::cout << "[서버] 연결 종료" << std::endl;  // ❌ 에러 종류 구분 없음
    if (on_close_) on_close_(self);
}
```

### 구분해야 하는 에러 3가지

| 에러 코드 | 의미 | 어떻게 처리해야 하나 |
|-----------|------|---------------------|
| `eof` | 클라이언트가 정상적으로 연결을 끊음 | 정상 종료. 로그만 남기고 세션 정리 |
| `operation_aborted` | `socket_.cancel()` 호출로 인해 작업이 취소됨 | 서버가 직접 종료시킨 것. 이미 처리 중이므로 별도 작업 불필요 |
| 그 외 | 네트워크 오류, 연결 강제 종료 등 | 에러 로그 남기고 세션 정리 |

### operation_aborted가 왜 특별하냐면

`stop()` 을 호출하면 이런 흐름이 됩니다:

```
server.stop_all() 호출
    ↓
각 세션의 stop() 호출
    ↓
socket_.cancel() → 대기 중이던 async_read_some 취소
    ↓
do_read 콜백이 ec = operation_aborted 로 실행됨
    ↓
on_close_ 호출 → remove_session 시도
    ↓
그런데 sessions_.clear()는 이미 stop_all()에서 했음
→ erase 해도 no-op이라 문제는 없지만 불필요한 동작
```

`operation_aborted`일 때는 "서버가 직접 종료시킨 것"이므로 별도로 `on_close_`를 호출하지 않아도 됩니다.

### 올바른 코드

```cpp
} else {
    if (ec == boost::asio::error::eof) {
        // 클라이언트가 정상적으로 끊음
        std::cout << "[서버] 클라이언트 정상 종료" << std::endl;
    } else if (ec == boost::asio::error::operation_aborted) {
        // 서버가 직접 cancel() 한 것 → 이미 stop_all()이 처리 중
        return;
    } else {
        // 예상치 못한 에러
        std::cout << "[서버] read 에러: " << ec.message() << std::endl;
    }
    if (on_close_) on_close_(self);
}
```

---

## 개선 3. Server `this` 캡처 위험

### 관련 챕터
Chapter 7 - 콜백보다 먼저 사라질 수 있는 객체를 `this`나 `&`로 캡처하지 말 것

### 문제 설명

현재 Session을 생성할 때 `on_close` 콜백을 이렇게 넘깁니다:

```cpp
auto session = std::make_shared<Session>(
    std::move(socket), io_,
    [this](std::shared_ptr<Session> s) { remove_session(s); }
    // ❌ Server의 raw this 포인터를 람다가 캡처
);
```

이 람다는 Session 안에 저장됩니다:
```
Session → on_close_ (람다) → Server의 this 포인터
```

### 언제 문제가 되냐면

```
[위험 시나리오]

1. Session이 생성됨 (on_close_ 람다 안에 Server this 저장)
2. 어떤 이유로 Server가 먼저 소멸됨
3. 뒤늦게 Session의 콜백이 실행됨
4. 람다 안의 this → 이미 소멸된 Server에 접근
5. 크래시 💥
```

현재 `main()`에서 Server가 스택에 생성되고 Session들보다 오래 살기 때문에 당장 터지지는 않습니다.
하지만 Server를 동적 할당(`make_shared`)으로 바꾸는 순간 언제든 터질 수 있는 잠재적 버그입니다.

### 올바른 코드

Server를 `enable_shared_from_this`로 만들고 `weak_ptr`로 캡처합니다.

```cpp
class Server : public std::enable_shared_from_this<Server> {
    ...
    void start_accept() {
        ...
        // weak_ptr로 캡처 → Server 소멸 시 람다가 안전하게 처리
        std::weak_ptr<Server> weak_self = weak_from_this();

        auto session = std::make_shared<Session>(
            std::move(socket), io_,
            [weak_self](std::shared_ptr<Session> s) {
                if (auto self = weak_self.lock()) {  // 살아있는지 확인
                    self->remove_session(s);
                }
                // Server가 이미 소멸됐으면 아무것도 안 함 (안전)
            }
        );
        ...
    }
};
```

### weak_ptr을 쓰는 이유

```
현재 (raw this 캡처):
    Session → on_close_ → Server raw this 포인터
    Server → sessions_ → Session shared_ptr
    → 순환 참조는 아님
    → 단, Server가 먼저 소멸되면 this가 댕글링 포인터가 됨 💥

weak_ptr 캡처 시:
    Session → on_close_ → Server weak_ptr  (카운터 증가 없음)
    Server → sessions_ → Session shared_ptr
    → Server 소멸 시 weak_ptr.lock() = nullptr → 안전하게 처리 ✅
```

---

## 요약

| # | 문제 | 챕터 | 영향 |
|---|------|------|------|
| 1 | `do_write` 에러 시 `on_close_` 미호출 | Ch8 에러 전파 | 메모리 누수 (좀비 세션) |
| 2 | 에러 종류 미구분 | Ch8 유용한 에러 코드 | 불필요한 로그, 잘못된 처리 |
| 3 | Server `this` raw 캡처 | Ch7 댕글링 포인터 | 잠재적 크래시 |

---

## 적용된 변경 사항

### 개선 1 — `do_write` 에러 처리 (`server.cpp` 64~72번 줄)

```cpp
} else {
    if (ec == boost::asio::error::operation_aborted) {
        return;
    }
    std::cout << "[서버] write 에러: " << ec.message() << std::endl;
    if (on_close_) on_close_(self);  // 추가: 세션 목록에서 제거
}
```

### 개선 2 — 에러 종류 구분 (`server.cpp` 47~57번 줄)

```cpp
if (ec == boost::asio::error::eof) {
    std::cout << "[서버] 클라이언트 정상 종료" << std::endl;
} else if (ec == boost::asio::error::operation_aborted) {
    return;  // 서버가 직접 cancel() 한 것 → 추가 처리 불필요
} else {
    std::cout << "[서버] read 에러: " << ec.message() << std::endl;
}
if (on_close_) on_close_(self);
```

### 개선 3 — 댕글링 포인터 방지 (`server.cpp` 99번, 107~115번, 140번 줄)

변경 전:
```cpp
// Server가 스택 객체 → weak_from_this() 사용 불가
Server server(io, 8080);

// raw this 캡처 → Server 소멸 시 댕글링 포인터
[this](std::shared_ptr<Session> s) { remove_session(s); }
```

변경 후:
```cpp
// shared_ptr로 생성 → weak_from_this() 동작
auto server = std::make_shared<Server>(io, 8080);
server->start();  // 생성자에서 shared_from_this() 호출 금지 → start()로 분리

// weak_ptr 캡처 → Server 소멸 시 lock() = nullptr → 안전
[weak_self](std::shared_ptr<Session> s) {
    if (auto self = weak_self.lock()) {
        self->remove_session(s);
    }
}
```
