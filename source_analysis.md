# Session 클래스 - shared_ptr
```
>> Boost.Asio Session 패턴의 관례
생성자          → 멤버변수 초기화만
start()        → 비동기 작업 시작 (shared_from_this 사용)

>> 왜 관례가 됐냐면
생성자 실행 중
─────────────────────────────
shared_ptr 등록 아직 안 됨
→ shared_from_this() 사용 불가
→ do_read() 호출 불가


start() 실행 시점
─────────────────────────────
make_shared 완료
→ shared_ptr 등록 완료
→ shared_from_this() 사용 가능
→ do_read() 호출 가능

>> 항상 이 패턴으로 씁니다
// 항상 이 두 줄 세트
auto session = std::make_shared<Session>(...);
session->start();

>> 한 줄 요약
Boost.Asio에서 start() 는 필수 관례입니다.
생성자에서 비동기 작업 시작하면 항상 크래시 위험이 있습니다.
```