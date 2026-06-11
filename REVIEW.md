# Echo Server 코드 리뷰

## 전체 구조

```
main()
 ├─ io_context        ← 비동기 작업의 중심 엔진
 ├─ work_guard        ← 스레드가 일찍 종료되지 않도록 보호
 ├─ Server            ← 클라이언트 연결을 받는 역할
 │    └─ Session[]    ← 클라이언트 1명당 1개 생성
 └─ threads[]         ← io_context를 실행하는 일꾼들
```

---

## 1. MemoryPool

```cpp
class MemoryPool {
    MemoryPool(std::size_t block_size, std::size_t block_count)
    void* allocate()
    void  deallocate(void* ptr)
};
```

### 역할
`new`/`delete`를 반복하면 메모리 단편화와 성능 저하가 생긴다.
MemoryPool은 미리 메모리를 덩어리로 잡아두고 재사용한다.

### 동작 방식
```
초기화: [블록0][블록1][블록2]...[블록99]  → free_list(스택)에 모두 등록
할당:   free_list에서 꺼내서 반환
반납:   free_list에 다시 넣음
```

### 주요 설계 결정

**왜 템플릿이 아니라 런타임 크기인가?**

원래 `MemoryPool<sizeof(Session), 100>`처럼 템플릿으로 작성했으나,
`sizeof(Session)`은 클래스 정의가 끝나야 알 수 있다.
Session 클래스 안에서 `sizeof(Session)`을 쓰면 "아직 완성되지 않은 타입"이라는
컴파일 에러가 발생하므로, 크기를 생성자 인수로 받는 구조로 변경했다.

```cpp
// 클래스 안 (Session 정의 완료 전) → 크기 모름 → 선언만
static MemoryPool pool_;

// 클래스 밖 (Session 정의 완료 후) → 크기 앎 → 정의
MemoryPool Session::pool_{sizeof(Session), Session::MAX_SESSIONS};
```

**storage_가 `std::vector<char>`인 이유**

`::operator new`를 통해 할당하므로 실제로는 `max_align_t` 정렬이 보장된다.
표준 문서상 `char` 정렬(1바이트)만 명시하지만, 모든 실제 구현에서 문제없다.

**mutex가 필요한 이유**

여러 스레드가 동시에 Session을 생성/소멸할 수 있으므로
`free_list_` 접근을 `mutex`로 보호한다.

---

## 2. Session

```cpp
class Session : public std::enable_shared_from_this<Session> {
    static void* operator new(std::size_t)   // MemoryPool에서 할당
    static void  operator delete(void* ptr)  // MemoryPool에 반납
    void start()   // 읽기 시작
    void stop()    // 소켓 종료
};
```

### 역할
클라이언트 1명과의 통신을 전담한다.
받은 데이터를 그대로 돌려보내는 에코 동작을 수행한다.

### 생명주기
```
Server가 연결 수락
    → Session 생성 (MemoryPool에서 메모리)
        → start() → do_read() 반복
            → 연결 끊기면 on_close_ 콜백 호출
                → Server가 sessions_에서 제거
                    → shared_ptr 참조 카운트 0 → Session 소멸
```

### enable_shared_from_this

`Session`은 항상 `shared_ptr`로 관리된다.
비동기 콜백 안에서 `this`를 직접 쓰면, 콜백 실행 전에 Session이 소멸될 수 있다.
`shared_from_this()`로 `shared_ptr`을 만들어 콜백이 살아있는 동안 Session을 보호한다.

```cpp
// 잘못된 예: 콜백 실행 전에 Session이 죽으면 크래시
socket_.async_read_some(..., [this](auto ec, auto len) { ... });

// 올바른 예: self가 살아있는 동안 Session 보호
auto self = shared_from_this();
socket_.async_read_some(..., [this, self](auto ec, auto len) { ... });
```

### strand

각 Session은 자신만의 `strand`를 가진다.

- **strand란?** 같은 strand에 올라온 작업들은 절대 동시에 실행되지 않는다는 보장
- **왜 필요한가?** 여러 스레드가 io_context를 공유하므로, 같은 Session의 read/write가 동시에 실행될 수 있다
- **어느 스레드가 실행하는가?** 고정되지 않음. 유휴 스레드가 가져간다

```
Session A: read ─▶ write ─▶ read ─▶ write  (순서 보장)
Session B: read ─▶ write ─▶ read ─▶ write  (Session A와 완전히 독립)
```

### do_read / do_write 루프

```
do_read() 호출
    → 데이터 수신 대기 (비동기, 스레드 점유 없음)
        → 수신 완료 → do_write() 호출
            → 데이터 송신 (비동기)
                → 송신 완료 → do_read() 호출 (반복)
```

에러 종류별 처리:
- `eof`: 클라이언트가 정상적으로 연결을 끊음
- `operation_aborted`: `stop()`으로 소켓을 취소했을 때 → 조용히 종료
- 그 외: 에러 메시지 출력 후 종료

---

## 3. Server

```cpp
class Server : public std::enable_shared_from_this<Server> {
    void start()      // 연결 받기 시작
    void stop_all()   // 모든 Session 종료
};
```

### 역할
새 클라이언트 연결을 수락하고 Session을 생성한다.
`sessions_`로 모든 Session의 수명을 관리한다.

### start_accept 루프

```
start_accept() 호출
    → async_accept() 대기
        → 연결 수락 → Session 생성 → sessions_에 추가 → session->start()
            → 다시 start_accept() 호출 (반복)
```

연결이 들어올 때마다 즉시 다음 연결 대기를 등록하므로 연속으로 연결을 받을 수 있다.

### 순환 참조 방지 (weak_from_this)

```
Server → sessions_ → Session → on_close_ 콜백 → ???
```

콜백이 `shared_ptr<Server>`를 캡처하면:
```
Server → Session → Server (순환) → 둘 다 영원히 소멸 안 됨
```

`weak_ptr`로 캡처하면:
```
Server → Session → weak_ptr<Server> (소유권 없음) → 순환 없음
```

```cpp
[weak_self](std::shared_ptr<Session> s) {
    if (auto self = weak_self.lock()) {  // Server가 살아있을 때만 실행
        self->remove_session(s);
    }
}
```

`lock()`은 Server가 살아있으면 `shared_ptr` 반환, 죽었으면 `nullptr` 반환.

### sessions_ 관리

`std::set<shared_ptr<Session>>`으로 Session을 소유한다.
Session이 종료되면 `remove_session()`으로 set에서 제거 → 참조 카운트 0 → Session 소멸.
`mutex_`로 멀티스레드 접근을 보호한다.

---

## 4. main

```cpp
int main() {
    io_context io;
    auto work = make_work_guard(io);   // 스레드 조기 종료 방지
    auto server = make_shared<Server>(io, 8080);
    server->start();

    signal_set signals(io, SIGINT, SIGTERM);
    signals.async_wait([&](auto, auto) {
        server->stop_all();
        work.reset();   // work_guard 해제
        io.stop();      // 스레드 종료
    });

    // CPU 코어 수만큼 스레드 생성
    vector<thread> threads;
    for (int i = 0; i < hardware_concurrency(); i++)
        threads.emplace_back([&io] { io.run(); });

    for (auto& t : threads) t.join();
}
```

### work_guard

`io.run()`은 처리할 작업이 없으면 즉시 반환한다.
`work_guard`는 "작업이 없어도 종료하지 마라"고 보장한다.

종료 시 순서:
```
Ctrl+C
 → stop_all(): 모든 Session 소켓 닫기
 → work.reset(): work_guard 해제
 → io.stop(): io_context 중단
 → 스레드들 io.run() 에서 반환
 → join() 완료 → 프로그램 종료
```

### 멀티스레드

`hardware_concurrency()`로 CPU 코어 수만큼 스레드를 생성한다.
모든 스레드가 같은 `io_context`를 공유하므로, 비동기 작업이 완료되면
유휴 스레드가 자동으로 가져가서 처리한다.

---

## 개선 가능한 부분

| 항목 | 현재 | 개선 방향 |
|---|---|---|
| 버퍼 크기 | 1024바이트 고정 | 동적 크기 또는 설정값으로 |
| MAX_SESSIONS | 100 하드코딩 | 생성자 인수로 |
| 로그 | cout 직접 출력 | 로그 레벨 관리 |
| 에러 처리 | 콘솔 출력 후 종료 | 재연결 또는 복구 로직 |
