# ElevenLabs Captions for OBS - Technical Guide

## Architecture Overview

```
OBS Audio Source (float32, 48kHz)
    │
    ▼
Audio Capture Callback
    ├─ OBS 리샘플러로 48kHz mono int16 변환
    ├─ 0.1초 단위로 모아 Base64 인코딩
    └─ JSON 메시지로 래핑
    │
    ▼
ElevenLabs WebSocket (wss://api.elevenlabs.io/v1/speech-to-text/realtime)
    ├─ 인증: xi-api-key HTTP 헤더
    ├─ 설정: URL 쿼리파라미터 (model_id, audio_format, commit_strategy 등)
    └─ 응답: message_type 기반 JSON
    │
    ▼
Message Handler
    ├─ session_started → "Listening..." 표시
    ├─ partial_transcript → 실시간 부분 텍스트 표시
    └─ committed_transcript → 확정 텍스트 표시
    │
    ▼
OBS Text Source (text_ft2_source_v2 / text_gdiplus)
    └─ 화면에 자막 렌더링
```

## ElevenLabs Scribe v2 WebSocket Protocol

### Connection

```
URL: wss://api.elevenlabs.io/v1/speech-to-text/realtime
     ?model_id=scribe_v2_realtime
     &audio_format=pcm_48000
     &commit_strategy=vad
     &language_code=ko
     &vad_silence_threshold_secs=0.4
     &vad_threshold=0.4

Header: xi-api-key: <YOUR_API_KEY>
```

### Client → Server (Audio Chunk)

```json
{
  "message_type": "input_audio_chunk",
  "audio_base_64": "<base64-encoded PCM16 audio>",
  "commit": false,
  "sample_rate": 48000
}
```

### Server → Client (Responses)

| message_type | 설명 |
|---|---|
| `session_started` | 세션 시작, `session_id` 포함 |
| `partial_transcript` | 실시간 부분 텍스트 (`text` 필드) |
| `committed_transcript` | VAD에 의해 확정된 텍스트 |
| `committed_transcript_with_timestamps` | 단어별 타임스탬프 포함 확정 텍스트 |
| `auth_error`, `quota_exceeded`, 등 | 에러 (`error` 필드) |

### Audio Format

- **인코딩**: PCM 16-bit signed little-endian
- **샘플레이트**: 48000 Hz (OBS 네이티브, 다운샘플링 불필요)
- **채널**: Mono (1ch)
- **전송방식**: Base64 인코딩 후 JSON 래핑

## Soniox vs ElevenLabs 비교

| 항목 | Soniox | ElevenLabs |
|------|--------|------------|
| WebSocket URL | `wss://stt-rt.soniox.com/transcribe-websocket` | `wss://api.elevenlabs.io/v1/speech-to-text/realtime` |
| 인증 | config JSON에 api_key | xi-api-key HTTP 헤더 |
| 설정 전달 | Open 후 JSON 메시지 | URL 쿼리파라미터 |
| 오디오 전송 | Raw binary PCM | JSON + base64 |
| 샘플레이트 | 16kHz (48→16 다운샘플링) | 48kHz 네이티브 지원 |
| 응답 형식 | `tokens[]` 배열 + `is_final` | `message_type` 기반 분기 |
| 발화 종료 | `<end>` 토큰 | `committed_transcript` 이벤트 |
| 내장 번역 | 지원 (one_way) | 미지원 |
| VAD 설정 | 서버 기본값 | 클라이언트 설정 가능 |

## Dependencies

| 라이브러리 | 버전 | 용도 |
|---|---|---|
| OBS Studio SDK | 31.1.1 | 플러그인 API |
| IXWebSocket | v11.4.5 | WebSocket 클라이언트 (WSS/TLS) |
| nlohmann/json | v3.11.3 | JSON 파싱 |
| mbedTLS | 3.6.4 (obs-deps) | TLS (macOS: OBS.app에 포함된 dylib, Windows: 정적 링크) |
| OpenSSL | 배포판 | TLS (Linux만) |

## Build

```bash
# macOS (arm64)
cmake --preset macos
cmake --build build_macos --config RelWithDebInfo

# 결과: build_macos/RelWithDebInfo/elevenlabs-caption-obs.plugin
```

## 릴리스

GitHub Actions는 저장소 설정에서 꺼 두었습니다(2026-12-27). 태그를 올려도 빌드되지 않으며, 로컬에서 빌드한 파일을 직접 올립니다. `.github/`의 워크플로를 다시 쓰려면 저장소 Settings → Actions에서 켭니다.

이 맥에서는 macOS용(arm64, x86_64)만 만들 수 있습니다. Windows와 Linux용은 해당 OS에서 빌드해야 하고, 마지막 릴리스는 0.1.5입니다. TLS 라이브러리(obs-deps mbedTLS)는 universal이라 Intel용 빌드에 따로 설치할 것이 없습니다.

### 빌드 번호

- 설정(configure)할 때마다 `cmake/.CMakeBuildNumber`의 번호가 1씩 올라갑니다. git에 없는 파일이라 다른 컴퓨터에는 없습니다.
- **마지막으로 공개한 번호보다 커야 합니다.** 0.1.5까지는 GitHub 실행 번호를 써서 값이 큽니다. 0.1.6은 `24723039848`입니다.
- 파일이 없거나 번호가 작으면 `printf 마지막_공개_번호 > cmake/.CMakeBuildNumber`로 맞춘 뒤 빌드합니다.

### 릴리스 절차

1. `buildspec.json`의 버전과 이 문서의 Changelog를 고치고 커밋, 푸시합니다.
2. `tools/headless/run.sh address`와 `tools/headless/run.sh thread`를 통과시킵니다.
3. 두 아키텍처의 설치 파일을 만듭니다. 설정 단계는 `.deps`를 함께 쓰므로 동시에 실행하지 않습니다.

   ```bash
   VERSION=$(jq -r .version buildspec.json)
   OUT=build_macos/release
   mkdir -p "$OUT"

   cmake --preset macos -B build_macos/arm64
   BUILD=$(cat cmake/.CMakeBuildNumber)
   cmake --preset macos -B build_macos/x86_64 -DCMAKE_OSX_ARCHITECTURES=x86_64 -DPLUGIN_BUILD_NUMBER="$BUILD"

   for ARCH in arm64 x86_64; do
     cmake --build "build_macos/$ARCH" --config Release
     cmake --install "build_macos/$ARCH" --config Release --prefix "$PWD/$OUT/$ARCH"
     cp "$OUT/$ARCH/elevenlabs-caption-obs.pkg" "$OUT/elevenlabs-caption-obs-$VERSION-macos-$ARCH.pkg"
   done
   ```

4. 버전, 빌드 번호, Homebrew 의존 여부를 확인합니다. 마지막 명령은 아무것도 출력하지 않아야 합니다.

   ```bash
   for ARCH in arm64 x86_64; do
     P="$PWD/$OUT/$ARCH/elevenlabs-caption-obs.plugin/Contents"
     defaults read "$P/Info" CFBundleShortVersionString
     defaults read "$P/Info" CFBundleVersion
     otool -L "$P/MacOS/elevenlabs-caption-obs" | grep homebrew
   done
   ```

5. 태그를 올리고 초안을 만든 뒤, 내용을 확인하고 공개합니다.

   ```bash
   git tag -a "$VERSION" -m "ElevenLabs Captions for OBS $VERSION"
   git push origin "$VERSION"
   gh release create "$VERSION" "$OUT"/elevenlabs-caption-obs-"$VERSION"-macos-*.pkg \
     --verify-tag --draft --title "ElevenLabs Captions for OBS $VERSION" --notes-file 릴리스노트.md
   gh release edit "$VERSION" --draft=false --latest
   ```

### OBS에 설치

```bash
# macOS
cp -r build_macos/RelWithDebInfo/elevenlabs-caption-obs.plugin \
  ~/Library/Application\ Support/obs-studio/plugins/
```

## Source Structure

```
ElevenlabsCaptionPlugin/
├── CMakeLists.txt              # 빌드 설정 (IXWebSocket, nlohmann/json)
├── CMakePresets.json            # 플랫폼별 프리셋
├── buildspec.json               # 플러그인 메타데이터, OBS SDK 버전
├── src/
│   ├── plugin-main.cpp          # 전체 플러그인 로직 (단일 파일)
│   ├── plugin-support.h         # 로깅 헤더
│   └── plugin-support.c.in      # 로깅 구현 (CMake 생성)
├── data/locale/en-US.ini        # i18n
├── cmake/                       # OBS 플러그인 CMake 인프라
├── docs/
│   └── technical-guide.md       # 이 문서
└── todo.txt                     # 프로젝트 할일
```

## Key Design Decisions

1. **48kHz 직접 전송**: ElevenLabs가 pcm_48000을 지원하므로 다운샘플링 제거 → 코드 단순화 + 음질 보존
2. **xi-api-key 헤더 인증**: Single-use token 발급 대신 직접 API 키 사용 → OBS 플러그인(로컬 실행)에 적합
3. **VAD commit_strategy**: 자동 음성 구간 감지로 수동 commit 불필요
4. **번역 제거**: ElevenLabs Scribe v2에 내장 번역 없음 → 필요 시 DeepL API 별도 연동
5. **Base64 인코딩**: ElevenLabs가 JSON+base64 요구 → `base64_encode()` 인라인 구현
6. **버튼 텍스트 토글**: `obs_property_set_description()`을 콜백 내에서 직접 호출. `return true`는 `RefreshProperties()`만 트리거하므로 `get_properties()` 재호출 없이 description 변경 반영

## Changelog

### 0.1.6 (2026-12-27)
- Fix: macOS에서 Homebrew `openssl@3`가 없으면 플러그인이 로드되지 않던 문제. OBS.app에 포함된 mbedTLS로 교체하고 인증서는 키체인에서 읽음
- Fix: 캡션 중 Test Connection을 누르면 진행 중인 세션이 망가지던 문제
- Fix: Test 연타, 테스트 중 소스 삭제, 단축키와 버튼 동시 조작 때의 크래시
- Fix: 음소거하거나 소스가 멈추면 15초 뒤 연결이 끊기고 미완성 자막이 남던 문제
- Fix: 잘못된 키로 대기 없이 무한 재연결하던 문제. 일시 오류는 3~30초 간격으로 재시도
- Fix: Test Connection이 키와 상관없이 "Test: Disconnected"로 끝나던 문제. 키가 유효한지 표시
- Fix: 확정 문장과 다음 문장이 공백 없이 붙던 문제
- Fix: Windows에서 Custom Text Width를 쓰면 자막이 보이지 않던 문제 (Soniox 플러그인에서 확인된 수정 적용)
- Improve: 캡션 중 글꼴과 색 변경 즉시 반영, 오디오 0.1초 단위 전송, 끊긴 네트워크 감지(ping)
- Test: `tools/headless` 회귀 시험 추가

### 0.1.5 (2026-04-12)
- Fix: Test Connection 성공 후 WebSocket 연결이 닫히지 않던 문제 수정
  - `Open` 콜백에서 "Connected OK!" 표시 후 `websocket->stop()` 호출
  - `session_started` 수신 시에도 연결 즉시 종료
  - 에러 응답 수신 시에도 연결 종료 추가

### 0.1.4 (2026-04-10)
- UX: 12개 프로퍼티에 툴팁 추가 (`obs_property_set_long_description`)
  - API Key: 발급 경로 + 무료/유료 플랜 안내
  - Audio Source: OBS 소스 요구사항 + 48kHz PCM16 WebSocket 송신 설명
  - Language: 57개 언어 지원, 정확한 언어 설정이 정확도에 미치는 영향
  - **VAD Threshold**: 0.1~0.9 범위별 추천값 (조용한 방 / 일반 / 시끄러운 환경)
  - **Silence Duration**: 0.3~3.0초 범위별 추천값 — 설교/강의 같은 연속 발화에서는 **낮은 값**이 자막 누적을 방지한다는 반직관적 동작 명시
  - Font / Text Color / Color 2 / Outline / Drop Shadow / Custom Width / Word Wrap: 간단 설명 + 플랫폼별 차이 (GDI+ vs FreeType)
- 참고: DeepgramCaptionPlugin v0.3.0의 툴팁 패턴과 동일한 방식 적용

### 0.1.3 (2026-04-10)
- Feature: 시스템 폰트 피커 (`obs_properties_add_font`) - 기존 드롭다운+슬라이더 대체
- Feature: 텍스트 색상 (`color1`, `color2`) - Gradient 지원 (macOS/Linux)
- Feature: 텍스트 효과 (`outline`, `drop_shadow`)
- Feature: 텍스트 레이아웃 (`custom_width`, `word_wrap`)
- Improve: 플랫폼별 텍스트 렌더링 (Windows: `text_gdiplus`, macOS/Linux: `text_ft2_source_v2`)

### 0.1.2 (2026-04-07)
- Fix: Start/Stop 버튼 텍스트가 클릭 후 토글되지 않던 문제 수정
  - `on_start_stop_clicked` 콜백에서 `obs_property_set_description()` 호출 추가

### 0.1.1
- Fix: Intel Mac (x86_64) 빌드 지원
- CI/CD: 태그 트리거 + 멀티플랫폼 빌드 + draft 릴리스 자동화

### 0.1.0
- Initial release: ElevenLabs Scribe v2 기반 실시간 자막 플러그인
