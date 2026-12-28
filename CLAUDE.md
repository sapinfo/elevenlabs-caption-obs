# ElevenLabs Captions for OBS

OBS Studio 플러그인 - ElevenLabs Scribe v2를 이용한 실시간 음성 자막

## Project

- **언어**: C++ (OBS Plugin API)
- **빌드**: CMake 3.28+ / Xcode (macOS) / MSVC (Windows)
- **의존성**: IXWebSocket v11.4.5, nlohmann/json v3.11.3, TLS: obs-deps mbedTLS (macOS는 OBS.app에 포함된 dylib, Windows는 정적) / Linux는 배포판 OpenSSL
- **OBS SDK**: 31.1.1
- **버전**: 0.1.6
- **소스**: `src/plugin-main.cpp` (단일 파일)

## Build

```bash
# macOS (arm64)
cmake --preset macos
cmake --build build_macos --config RelWithDebInfo

# macOS (x86_64): 별도 폴더에 빌드해 arm64 결과와 섞이지 않게 한다
cmake --preset macos -B build_macos/x86_64 -DCMAKE_OSX_ARCHITECTURES=x86_64
cmake --build build_macos/x86_64 --config RelWithDebInfo
```

## Test

```bash
tools/headless/run.sh address   # 가짜 서버로 전체 시나리오 (메모리 오류 검사)
tools/headless/run.sh thread    # 스레드 경합 검사
```

스레드, 연결, 오류 처리 코드를 고치면 둘 다 돌린다. 자세한 내용은 `tools/headless/README.md`.

**모든 테스트가 끝나면 플러그인을 OBS에서 제거한다**(David, 2026-12-27). David는 이 플러그인을 실제로 사용하지 않으며, OBS 설치는 테스트용이다.

- 제거 대상: `~/Library/Application Support/obs-studio/plugins/elevenlabs-caption-obs.plugin`. 같은 폴더의 다른 플러그인은 건드리지 않는다
- OBS가 실행 중이면 제거하지 않고, David에게 종료를 요청한다

## Release

- GitHub Actions는 저장소 설정에서 꺼 두었다(2026-12-27, David). 태그를 올려도 빌드되지 않는다. 워크플로 파일은 남아 있지만 쓰지 않는다
- 로컬에서 빌드한 `.pkg`를 `gh release`로 올린다. 절차는 `docs/technical-guide.md`의 "릴리스 절차"
- 빌드 번호(`cmake/.CMakeBuildNumber`, git에 없음)는 마지막으로 공개한 번호보다 커야 한다. 0.1.6은 `24723039848`
- 이 맥에서는 macOS용만 만들 수 있다. Windows와 Linux의 마지막 릴리스는 0.1.5

## Architecture

SonioxCaptionPlugin 구조 기반, Soniox → ElevenLabs 교체:
- WebSocket: `wss://api.elevenlabs.io/v1/speech-to-text/realtime`
- 인증: `xi-api-key` HTTP 헤더
- 오디오: PCM16 48kHz → Base64 → JSON
- 응답: `message_type` 기반 (`partial_transcript`, `committed_transcript`)
- VAD: `commit_strategy=vad` (자동 음성 구간 감지)
- 스레드: `control_mutex`가 start/stop/test/update/destroy를 직렬화한다. 정지 순서는 오디오 콜백 해제 → tick 스레드 join → WebSocket stop
- WebSocket 콜백 안에서 `stop()`을 부르지 않는다(자기 join → abort). `close()`를 쓴다
- 서버는 15초간 메시지가 없으면 연결을 끊는다. 음소거나 소스 정지 때는 tick 스레드가 무음을 보내 문장을 확정하고 연결을 유지한다
- 거부된 키 같은 영구 오류는 재연결하지 않고, 일시 오류는 3~30초 간격으로 재시도한다
- macOS에서 Homebrew 라이브러리에 링크하지 않는다(버전이 바뀌면 플러그인이 로드되지 않는다)

## Key Files

- `src/plugin-main.cpp` - 전체 플러그인 코드
- `CMakeLists.txt` - 빌드 설정 (플랫폼별 TLS 백엔드 포함)
- `CMakePresets.json` - 플랫폼별 프리셋
- `buildspec.json` - 플러그인 메타데이터 + 버전
- `.github/` - 멀티플랫폼 CI (Actions를 꺼서 현재 사용 안 함)
- `tools/headless/` - 가짜 서버 회귀 시험
- `docs/technical-guide.md` - 상세 기술 문서 (changelog 포함)

## Reference Projects

- `~/Documents/SonioxCaptionPlugIn/` - 원본 OBS 플러그인 (구조 템플릿)
- `~/Documents/ELSTTv2/` - ElevenLabs Scribe v2 웹앱 (API 패턴 참조)
