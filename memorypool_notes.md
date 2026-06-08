# MemoryPool 적용 노트

## 왜 MemoryPool이 필요한가?

현재 서버는 클라이언트가 연결될 때마다 `new`로 Session 객체를 생성하고,
연결이 끊길 때마다 `delete`로 해제합니다.

```
클라이언트 연결 → new Session (OS에 메모리 요청)
클라이언트 종료 → delete Session (OS에 메모리 반환)
```

이 과정의 두 가지 문제:

### 문제 1: 속도
`new`/`delete`는 OS에 메모리를 요청하는 시스템 콜입니다.
동시 접속자가 많아지면 이 비용이 누적되어 성능 저하로 이어집니다.

### 문제 2: 메모리 단편화
```
[할당 전]
[          빈 힙 메모리          ]

[할당/해제 반복 후]
[A][빈칸][B][빈칸][C][빈칸][D][빈칸]
```
빈 칸이 흩어져 있어서 큰 메모리를 연속으로 할당하기 어려워집니다.

---

## MemoryPool의 해결 방법

서버 시작 시 큰 메모리를 미리 잡아두고, 블록 단위로 나눠서 재사용합니다.

```
[서버 시작 시 미리 할당]
[블록0][블록1][블록2]...[블록99]

[클라이언트 연결]
free_list에서 블록 꺼내서 줌 (OS 요청 없음)

[클라이언트 종료]
블록을 free_list에 돌려놓음 (OS 반환 없음)
```

OS와 교신 없이 내부에서만 처리하므로 빠르고 단편화도 없습니다.

---

## MemoryPool 구조 분석

```cpp
template<std::size_t BLOCK_SIZE, std::size_t BLOCK_COUNT>
class MemoryPool {
public:
    MemoryPool() {
        // 서버 시작 시 블록 주소를 free_list에 미리 등록
        for (std::size_t i = 0; i < BLOCK_COUNT; i++) {
            free_list_.push(&pool_[i * BLOCK_SIZE]);
        }
    }

    void* allocate() {
        std::lock_guard<std::mutex> lock(mutex_);  // 스레드 안전
        if (free_list_.empty()) {
            throw std::bad_alloc();  // 풀 고갈 시 예외
        }
        auto ptr = free_list_.top();  // 꺼내기
        free_list_.pop();
        return ptr;
    }

    void deallocate(void* ptr) {
        std::lock_guard<std::mutex> lock(mutex_);  // 스레드 안전
        free_list_.push(ptr);  // 돌려놓기
    }

private:
    alignas(std::max_align_t) char pool_[BLOCK_SIZE * BLOCK_COUNT];
    //  ↑ 정렬 보장. 없으면 크래시 가능
    std::stack<void*> free_list_;
    std::mutex mutex_;
};
```

### alignas(std::max_align_t) 가 왜 필요한가?

CPU는 메모리를 읽을 때 특정 배수 주소에서만 올바르게 읽습니다.
예를 들어 8바이트 변수는 8의 배수 주소에 있어야 합니다.

`char pool_[]`은 1바이트 정렬이 기본이라서, 그 안에서 꺼낸 블록을
객체로 쓰면 정렬이 맞지 않아 크래시가 날 수 있습니다.

`alignas(std::max_align_t)`는 "가장 엄격한 정렬 기준에 맞춰라"는 의미로,
어떤 타입의 객체든 안전하게 담을 수 있게 됩니다.

### mutex_ 가 왜 필요한가?

이 서버는 멀티스레드로 동작합니다 (코어 수만큼 스레드 생성).
여러 스레드가 동시에 `allocate()`를 호출하면:

```
스레드 A: free_list_.top() → 블록0 주소 읽음
스레드 B: free_list_.top() → 블록0 주소 읽음  (같은 블록!)
스레드 A: free_list_.pop()
스레드 B: free_list_.pop()
→ 두 스레드가 같은 블록을 사용 → 데이터 오염 💥
```

`mutex_`로 한 번에 한 스레드만 접근하도록 막아야 합니다.

---

## 현재 코드에 적용하는 방법

### 적용 대상: Session만

| 객체 | 할당 시점 | 풀 적용 여부 |
|------|---------|------------|
| Server | 서버 시작 시 1회 | ❌ 효과 없음 |
| Session | 클라이언트 연결마다 | ✅ 효과 큼 |

Session 하나의 크기는 약 1100~1150 bytes이며,
그 중 `char data_[1024]` 버퍼가 대부분을 차지합니다.

### 방법: operator new / delete 재정의

C++에서 클래스의 메모리 할당 방식을 바꾸는 가장 깔끔한 방법입니다.

```cpp
class Session {
public:
    static constexpr std::size_t MAX_SESSIONS = 100;

    // new Session(...) 시 OS 대신 pool에서 꺼냄
    static void* operator new(std::size_t) {
        return pool_.allocate();
    }

    // delete session 시 OS 대신 pool에 돌려놓음
    static void operator delete(void* ptr) noexcept {
        pool_.deallocate(ptr);
    }

private:
    static MemoryPool<sizeof(Session), MAX_SESSIONS> pool_;
};
```

### 주의: make_shared → shared_ptr(new) 로 변경 필요

`make_shared<Session>()`은 객체와 제어 블록(참조 카운터)을 한 번에 할당합니다.
이 방식에서는 `operator new` 재정의가 적용되지 않습니다.

```cpp
// make_shared: OS가 (Session + 제어블록)을 한 번에 할당 → operator new 무시됨
auto session = std::make_shared<Session>(...);

// shared_ptr(new): new Session은 pool에서, 제어블록만 OS에서 할당
auto session = std::shared_ptr<Session>(new Session(...));
```

`shared_ptr(new Session(...))`으로 바꿔야 `operator new` 재정의가 동작합니다.

---

## 변경 요약

`server.cpp` 단일 파일만 수정합니다.

| 위치 | 변경 내용 |
|------|---------|
| 상단 include | `<stack>`, `<stdexcept>` 추가 |
| Session 클래스 위 | `MemoryPool` 템플릿 클래스 추가 |
| Session 클래스 내 | `operator new`, `operator delete`, `static pool_` 선언 추가 |
| Session 클래스 아래 | `Session::pool_` 정의 추가 |
| `start_accept()` | `make_shared<Session>` → `shared_ptr<Session>(new Session(...))` 변경 |
