# hdr

macOS `Terminal.app`처럼 OSC 52를 지원하지 않는 터미널에서 `rodeo`(또는 지정한 명령어)의 TTY `write`/`writev`를 인프로세스(`DYLD_INSERT_LIBRARIES`)로 인터포즈해 OSC 52 클립보드 쓰기 시퀀스를 가로채고, macOS 네이티브 `Pasteboard` API로 비동기 복사합니다.

PTY 프록시 프로세스를 두지 않습니다. 보류 중인 시퀀스가 없으면 일반 텍스트와 완전한 OSC 8 링크는 추가 시스템 호출 없이 원본 버퍼를 그대로 전달합니다. 색상과 링크가 많은 출력은 Apple Silicon과 Intel에서 최대 64개 위치를 한 번에 검사합니다.

## 주요 동작

- **터미널별 처리** — 같은 터미널에 연결된 `stdout`, `stderr`, `/dev/tty`의 분할 출력을 이어서 처리합니다. 한 터미널이 쓰기를 기다리는 동안 다른 터미널은 계속 출력할 수 있습니다. 자식 프로그램에 입력을 전달하는 PTY 마스터는 그대로 통과시킵니다.
- **OSC 52 필터링** — `write`, `writev`와 각각의 `$NOCANCEL` 변형을 가로채며, 경계를 넘어 분할된 시퀀스를 처리합니다. 본문은 4 MiB까지 허용하며 쿼리, 빈 값, 잘못된 패딩은 무시합니다. Base64 공백과 패딩 생략을 지원합니다.
- **종료와 취소** — BEL 또는 ST로 끝난 요청만 복사합니다. CAN이나 SUB로 취소하면 바로 다음 문자부터 다시 출력합니다.
- **논블로킹 출력** — 일부만 쓸 수 있으면 필터링한 부분까지 포함해 원본 입력에서 소비한 바이트 수를 반환합니다. 남은 입력은 호출자가 재시도할 수 있습니다. 읽기 전용 터미널에 쓰면 원래 오류를 반환하고 복사하지 않습니다.
- **비동기 복사** — macOS `Pasteboard`에 `public.utf8-plain-text`로 복사합니다. 현재 처리 중인 요청 외에 가장 최근 대기 요청 한 건만 보관합니다. 아래 최적화 빌드는 첫 유효한 복사 시 작업 스레드에서 클립보드 프레임워크를 불러옵니다.
- **메모리 관리** — Base64 본문은 수신하면서 디코딩합니다. 짧은 요청은 터미널 처리 공간을 재사용하고, 큰 요청은 디코딩한 버퍼를 복사 작업에 넘깁니다. `writev`에서 제어문 앞뒤에 연속된 일반 출력은 각각 묶어 씁니다.

## 빌드 및 설치

### Homebrew
```sh
brew install human30/tap/hdr
```

### 최적화 빌드
저장소 루트에서 실행합니다. `make`만 실행하면 `build/hdr`와 `build/libhdr.dylib`를 함께 사용할 수 있습니다. 기본 설치 경로는 `~/.local`입니다. 다른 경로를 쓰려면 `make install PREFIX=/원하는/경로`를 사용하세요.

```sh
make install
```

이 빌드는 클립보드 프레임워크를 첫 복사 때 불러옵니다. 빌드한 Mac에 `/bin/dash`가 있으면 실행 시간을 줄이기 위해 사용하며, 없으면 `/bin/sh`를 유지합니다. 사용자의 기본 셸과 설정 파일은 바꾸지 않습니다.

`make install`은 macOS의 파일 시스템 압축을 사용해 라이브러리의 디스크 사용량을 줄입니다. 지원되지 않으면 일반 복사로 설치합니다. 두 경우 모두 빌드 원본과 내용이 일치하는지 확인한 후 파일을 교체합니다. `wc -c`는 파일의 논리 크기를, `du -k`는 디스크 할당량을 표시합니다.

## 사용법

```sh
# rodeo 실행 (기본 대상)
hdr [rodeo 인자...]

# 임의 명령어 실행
hdr -- <명령어> [인자...]
```

### 선택 사항 — zsh에서 더 빠르게 실행하기

`hdr`가 `PATH`에 있으면 `source ./hdr-fast.zsh`(Homebrew 설치 시 `source "$(brew --prefix hdr)/share/hdr/hdr-fast.zsh"`)를 실행할 수 있습니다. 현재 zsh에서 `hdr`과 `hdr -- <명령어>`를 시작할 때 중간 셸 실행을 생략하며, 같은 디렉터리·상위 `lib`·심볼릭 링크 설치 구조를 모두 지원합니다. `command hdr`로 기본 실행기를 직접 쓸 수 있고 `unfunction hdr`로 함수를 해제합니다.

## 제약 사항 (macOS)

SIP로 보호되는 시스템 바이너리와 Hardened Runtime 정책에 따라 `DYLD_INSERT_LIBRARIES`가 차단될 수 있습니다. `#!/usr/bin/env node`처럼 시스템 인터프리터를 거치는 스크립트도 영향을 받습니다. 이 경우 주입이 허용되는 로컬 인터프리터를 직접 지정하세요. 예를 들어 `hdr -- /opt/homebrew/bin/node /path/to/script.js`로 실행합니다.

실행할 프로그램과 `libhdr.dylib`의 아키텍처가 맞아야 합니다. 예를 들어 `arm64e` 전용 실행 파일에 `arm64` 라이브러리를 로드하면 dyld가 실행을 중단할 수 있습니다. 라이브러리 경로에 목록 구분자인 `:`가 포함된 경우 `hdr`가 오류를 표시합니다.

같은 스레드에서 필터 처리 중 재진입한 쓰기와 `fork` 후 `exec` 전 자식의 쓰기는 필터를 거치지 않습니다.

## 테스트

저장소 루트에서 `./tests/run.sh`를 실행합니다. C 컴파일러와 Python 3이 필요합니다. Linux와 macOS에서 가상 터미널로 부분 쓰기, 시퀀스 분할과 취소, FD 재사용, 동시 출력, 스레드 취소, 시그널 재진입과 실행 스크립트를 검사합니다. 헤더 탐색 결과를 단순 검색과 비교하고, Base64 디코더의 문자별 처리와 4MiB 한계도 검사합니다.

macOS에서는 실제 dylib를 빌드하고 로컬 실행 파일에서 `/dev/tty`, `writev`, `$NOCANCEL`, `dup2`, `fork`와 종료 시 출력을 검사합니다. 비동기 한글 복사는 macOS가 발급한 별도 Pasteboard에서 검증하므로 시스템 클립보드를 변경하지 않습니다.

GitHub Actions는 PR과 `main` 푸시마다 두 운영체제에서 테스트합니다. macOS의 메모리와 스레드 검사도 로컬에서 실행할 수 있습니다.

```sh
./tests/run.sh -DHDR_SCALAR
./tests/run.sh -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
./tests/run.sh -fsanitize=thread -fno-omit-frame-pointer
```
