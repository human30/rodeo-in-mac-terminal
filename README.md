# hdr

macOS `Terminal.app`처럼 OSC 52를 지원하지 않는 터미널 환경에서 `rodeo`(또는 지정한 명령어)를 PTY로 실행해 OSC 52 클립보드 쓰기 시퀀스를 가로채고, 비동기 워커를 통해 `pbcopy`로 전달하는 래퍼입니다.

## 주요 동작

- **OSC 52 파싱 및 필터링**: 일반 출력 경로의 파싱·버퍼 복사를 줄이고 OSC 52(`ESC ] 52 ; <sel> ; <base64> BEL|ESC \`) 시퀀스를 추출해 화면 출력에서 제거합니다.
- **비동기 `pbcopy` 워커**: 단일 대기열 워커에서 최신 복사 요청을 유지하며, 기존 `LC_ALL`·`LC_CTYPE`을 제거하고 `LC_CTYPE=UTF-8`을 설정해 실행합니다.
- **비블로킹 PTY/표준 입력 I/O**: `O_NONBLOCK` + `unix.Poll` + 깨우기 파이프(`wakePipe`)로 입출력을 제어하고, 출력 오류나 종료 시 터미널 raw 모드 복원(`term.Restore`) 후 워커 종료를 대기합니다.
- **신호 및 종료 코드**: `SIGTERM`, `SIGHUP`, `SIGINT`를 자식 프로세스 그룹에 전달하며, 신호 종료 시 `128 + signal`, 비대화형 입력/사용법 오류 시 `2`, 래퍼 출력 오류 시 `1`을 반환합니다.

## 빌드 및 설치

```sh
go build -mod=readonly -trimpath -ldflags="-s -w" -o ~/.local/bin/hdr .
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

- `HDR_DEBUG` (비어 있으면 `RODEO_MAC_DEBUG` 폴백): 디버그 로그 파일 경로
- `HDR_PBCOPY` (비어 있으면 `RODEO_MAC_PBCOPY` 폴백, 기본값 `/usr/bin/pbcopy`): 클립보드 실행 바이너리 경로
