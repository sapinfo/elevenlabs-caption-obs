# 헤드리스 회귀 시험 (macOS)

실제 libobs와 실제 플러그인 소스를 가짜 ElevenLabs 서버(로컬)에 연결해 검증합니다.
OBS 창, 사용자 설정, API 키가 필요 없습니다. OBS.app이 설치돼 있고 `cmake --preset macos`를 한 번 실행한 상태여야 합니다.

```bash
tools/headless/run.sh address          # 전체 시나리오, 메모리 오류 검사 (약 35초)
tools/headless/run.sh thread           # 전체 시나리오, 스레드 경합 검사 (약 35초)
tools/headless/run.sh address mute     # 하나만
```

| 시나리오 | 확인하는 것 |
|---|---|
| `speech` | 부분/확정 자막, 문장 사이 공백, 스타일 즉시 반영, 전송 단위 0.1초 이상 |
| `mute`, `source_stops` | 오디오가 끊겨도 문장이 확정되고 20초 뒤에도 연결 유지 |
| `bad_key` | 거부된 키로 재연결하지 않고 오류 문구 유지 |
| `rate_limited` | 일시 오류는 간격을 두고 재시도, 대기 중 Stop이 멈추지 않음 |
| `test_ok`, `test_bad_key` | Test Connection 결과가 정확하고 화면에 남음 |
| `test_while_captioning` | 캡션 중 Test를 눌러도 세션 유지 |
| `destroy_during_test`, `toggle_stress` | 연타, 동시 조작, 삭제 시 크래시 없음 |

화면 렌더링(글꼴, 외곽선, 줄바꿈)은 검증하지 않으므로 OBS에서 눈으로 확인합니다.

## 실제 서버 시험

`ELEVENLABS_API_KEY` 환경 변수의 키로 약 1분 동안 실제 API를 씁니다(소액 과금). 키는 출력하지 않습니다.

```bash
say -v Yuna -o /tmp/ko.aiff "안녕하세요. 자막을 시험합니다. [[slnc 1500]] 이 문장은 중간에 끊깁니다"
afconvert -f WAVE -d LEI16@48000 -c 1 /tmp/ko.aiff /tmp/ko.wav
tools/headless/run.sh address live /tmp/ko.wav
```
