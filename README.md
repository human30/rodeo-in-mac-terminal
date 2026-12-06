# hdr

macOS `Terminal.app`처럼 OSC 52를 지원하지 않는 터미널에서 `rodeo`(또는 지정한 명령어)의 `write`/`writev`를 인프로세스(`DYLD_INSERT_LIBRARIES` / Linux `LD_PRELOAD`)로 인터포즈해 OSC 52 클립보드 쓰기 시퀀스를 가로채고 비동기 `pbcopy` 워커로 전달합니다.

PTY 프록시 프로세스를 두지 않아 입력 지연이 0 ms이며 일반 출력 경로는 SIMD `memchr` 스캔 후 원본 버퍼를 복사 없이 그대로 전달합니다(`0.001 ms` 미만).

## 주요 동작

- **제로-PTY 인프로세스 인터포즈**: `rodeo`가 터미널 TTY에 직접 연결되므로 추가 PTY 홉·컨텍스트 스위칭·`termios`/`SIGWINCH` 중계가 없습니다.
- **OSC 52 파싱 및 필터링**: 청크 분할(`write`/`writev` 경계 포함), 4 MiB 본문 상한, `?`/빈 페이로드 무시, 공백·패딩 허용 Base64 디코딩을 지원하며 화면 출력에서 OSC 52만 제거합니다.
- **비동기 `pbcopy` 워커**: 첫 복사 시 지연 기동되는 단일 대기열(최신 1건 유지) 스레드에서 `LC_ALL`·`LC_CTYPE`·프리로드 변수를 제거하고 `LC_CTYPE=UTF-8`로 2초 타임아웃과 함께 실행합니다.

## 빌드 및 설치

### Homebrew (macOS 권장)
```sh
brew install human30/tap/hdr
```

### 수동 빌드 (macOS)
```sh
mkdir -p ~/.local/bin
cc -O3 -dynamiclib -o ~/.local/bin/libhdr.dylib libhdr.c -lpthread
install -m 755 hdr ~/.local/bin/hdr
```

### Linux (테스트용)
```sh
mkdir -p ~/.local/bin
cc -O3 -shared -fPIC -o ~/.local/bin/libhdr.so libhdr.c -ldl -lpthread
install -m 755 hdr ~/.local/bin/hdr
```

## 사용법

```sh
# rodeo 실행 (기본 대상)
hdr [rodeo 인자...]

# 임의 명령어 실행
hdr -- <명령어> [인자...]

# 디버그 로그 기록 (클립보드 평문은 기록하지 않음)
hdr --debug /tmp/hdr.log [rodeo 인자...]
```

## 환경변수

- `HDR_DEBUG` (비어 있으면 `RODEO_MAC_DEBUG` 폴백): 디버그 로그 파일 경로 (`0600`)
- `HDR_PBCOPY` (비어 있으면 `RODEO_MAC_PBCOPY` 폴백, 기본값 `/usr/bin/pbcopy`): 클립보드 실행 바이너리 경로

## 제약 사항 (macOS)

macOS 커널 정책상 SIP 보호 시스템 바이너리(`/usr/bin/*`, `/bin/*`) 및 `allow-dyld-environment-variables`가 없는 Hardened Runtime 서명 바이너리에는 `DYLD_INSERT_LIBRARIES`가 적용되지 않습니다. `codesign -dvv $(which rodeo)`에서 `runtime` 플래그가 없는 로컬/Homebrew/ad-hoc 서명 바이너리에서 동작합니다.
