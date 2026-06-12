# Nucleo-G0B1RE Dual-Bank UART Firmware Update

STM32G0B1RE의 듀얼뱅크 플래시를 사용하여 실행 중인 애플리케이션의 반대편
뱅크를 STM32CubeProgrammer UART 연결로 업데이트하는 Zephyr 애플리케이션입니다.

## 동작 구조

- Bank1 실행 중에는 Bank2를 지우고 새 펌웨어를 기록합니다.
- Bank2 실행 중에는 Bank1을 지우고 새 펌웨어를 기록합니다.
- 현재 실행 중인 뱅크에 대한 쓰기와 지우기는 거부합니다.
- 업데이트 이미지의 벡터 테이블을 확인한 후 bank swap 옵션을 변경합니다.
- STM32CubeProgrammer의 Verify 완료 또는 `GO` 명령 수신 후 새 뱅크로 전환하고
  option-byte launch를 통해 리셋합니다.
- 펌웨어 기록 후 명령이 5초 동안 없으면 fallback으로 bank swap을 수행합니다.
- 부팅 시 현재 뱅크와 애플리케이션 버전을 콘솔에 출력합니다.

앱 전용 devicetree overlay는 플래시를 다음과 같이 구성합니다.

| CPU 주소 | 크기 | 용도 |
|---|---:|---|
| `0x08000000` | 256 KiB | 현재 실행 애플리케이션 |
| `0x08040000` | 256 KiB | 업데이트 대상 애플리케이션 |

Bank swap 후에는 새 펌웨어가 들어 있는 물리 뱅크가 `0x08000000`에 매핑됩니다.
따라서 펌웨어는 항상 `0x08000000` 기준으로 빌드하고 CubeProgrammer에서도 생성된
binary 파일의 다운로드 주소를 `0x08000000`으로 지정합니다. Updater는 해당 쓰기
요청을 실행 중이지 않은 반대편 뱅크 `0x08040000`으로 내부 리매핑합니다.

## 지원하는 CubeProgrammer UART 명령

애플리케이션은 STM32 UART bootloader 프로토콜의 다음 명령을 처리합니다.

- Get
- Get Version
- Get ID
- Read Memory
- Go
- Write Memory
- Erase
- Extended Erase

Erase 명령은 요청 범위와 관계없이 현재 실행 중이지 않은 뱅크 전체만 지웁니다.
Write Memory 명령은 업데이트 뱅크 주소만 허용합니다.

CubeProgrammer 장치 초기화를 위해 Read Memory 명령은 플래시 외에도 SRAM,
디바이스 정보 영역 및 옵션 바이트 영역에 대한 읽기를 허용합니다. 해당 영역에
대한 Write Memory와 Erase는 허용하지 않습니다.

## 버전 설정

기본 애플리케이션 버전은 `1.2.0`입니다. 빌드할 버전은 다음처럼 지정합니다.

```powershell
west build -p always -b nucleo_g0b1re -d build\nucleo_g0b1re_hello_world `
  apps\nucleo_g0b1re_hello_world -- -DCONFIG_APP_VERSION_STRING=\"1.1.0\"
```

## 기본 빌드

```powershell
cd C:\Users\[user name]\zephyrproject
west build -p always -b nucleo_g0b1re -d build\nucleo_g0b1re_hello_world `
  apps\nucleo_g0b1re_hello_world
```

## 최초 다운로드

최초 애플리케이션은 ST-LINK를 사용하여 다운로드합니다.

```powershell
west flash -d build\nucleo_g0b1re_hello_world
```

싱글뱅크 옵션 상태라면 첫 부팅에서 듀얼뱅크를 활성화하고 자동 리셋합니다.

## STM32CubeProgrammer 업데이트

1. 빌드 결과의 `build\nucleo_g0b1re_hello_world\zephyr\zephyr.bin`을 선택합니다.
2. STM32CubeProgrammer에서 UART 연결을 선택합니다.
3. ST-LINK Virtual COM Port를 `115200 baud`, `Even parity`로 연결합니다.
4. 다운로드 주소를 `0x08000000`으로 설정합니다.
5. Verify 또는 `Run after programming` 중 하나를 활성화하고 다운로드합니다.

`Run after programming`이 보내는 `GO` 명령이 bank swap과 리셋을 시작합니다.
Verify 완료 시에도 bank swap을 수행하며, 둘 다 사용하지 않은 경우에는 마지막
쓰기 이후 5초 뒤 fallback으로 bank swap과 리셋을 수행합니다.

Verify와 `Run after programming`을 동시에 활성화하면 Verify 완료 직후 보드가
리셋되어 뒤이어 전송되는 `GO`가 실패로 표시될 수 있습니다.

## STM32CubeProgrammer CLI 업데이트

아래 예시는 Windows PowerShell과 STM32CubeProgrammer 기본 설치 경로를 사용합니다.
`COM5`는 실제 ST-LINK Virtual COM Port 번호로 변경해야 합니다.

```powershell
$programmer = "C:\Program Files\STMicroelectronics\STM32Cube\STM32CubeProgrammer\bin\STM32_Programmer_CLI.exe"
$firmware = "C:\Users\[user name]\zephyrproject\build\nucleo_g0b1re_hello_world\zephyr\zephyr.bin"
$port = "COM5"
```

사용 가능한 UART 포트를 확인합니다.

```powershell
& $programmer -l uart
```

UART 연결만 확인하려면 다음 명령을 실행합니다.

```powershell
& $programmer -c port=$port br=115200 P=EVEN db=8 sb=1 fc=OFF
```

펌웨어를 다운로드하고 Verify 완료 후 bank swap하는 권장 명령입니다.

```powershell
& $programmer `
  -c port=$port br=115200 P=EVEN db=8 sb=1 fc=OFF `
  -d $firmware 0x08000000 `
  -v
```

- `-d ... 0x08000000`: 바이너리를 `0x08000000` 기준으로 다운로드합니다. 애플리케이션
  updater가 실제 쓰기 주소를 현재 실행 중이지 않은 뱅크로 리매핑합니다.
- `-v`: 반대편 뱅크에 기록된 데이터를 Verify합니다. Verify 완료 후 updater가 bank
  swap과 reset을 수행합니다.
- `-g 0x08000000`: `GO` 명령을 보내 bank swap과 option-byte reset을 시작합니다.

Verify 없이 GO로 업데이트를 완료하려면 다음 명령을 사용합니다.

```powershell
& $programmer `
  -c port=$port br=115200 P=EVEN db=8 sb=1 fc=OFF `
  -d $firmware 0x08000000 `
  -g 0x08000000
```

현재 updater는 Verify 완료 시 즉시 리셋하므로 `-v`와 `-g`를 같은 명령에 함께
지정하지 않습니다.

CLI 상세 로그가 필요하면 `-log`와 `-vb 3`을 추가합니다.

```powershell
& $programmer `
  -c port=$port br=115200 P=EVEN db=8 sb=1 fc=OFF `
  -d $firmware 0x08000000 `
  -v `
  -log programmer.log `
  -vb 3
```

업데이트가 끝나면 option-byte launch로 보드가 자동 리셋됩니다. 새 부팅 로그에서
`Current bank`와 `Application version`이 변경되었는지 확인합니다.

## 콘솔 출력

일반 콘솔은 `USART2` ST-LINK Virtual COM Port의 `115200 8N1` 설정을 사용합니다.

```text
Flash mode: dual bank
Current bank: Bank 1
Update target bank: Bank 2
Application version: 1.2.0
Hello world
Executing...
Executing...
```

일반 실행 중에는 UART를 `115200 8N1`로 유지하고 `Executing...`을 1초마다
출력합니다. CubeProgrammer가 보내는 최초 `0x7F` 동기화 신호를 수신하면
업데이트 모드로 진입합니다.

업데이트 모드 진입 후 UART를 `115200 8E1`로 변경하고 콘솔 문자열 출력을
중단합니다. 이후 같은 UART는 CubeProgrammer 업데이트 프로토콜 전용으로
사용됩니다. CubeProgrammer는 연결 과정에서 `0x7F` 전송을 한 번만 재시도한 뒤
연결을 종료하므로 3회 연속 수신을 업데이트 진입 조건으로 사용할 수 없습니다.

## 주의사항

- 옵션 바이트 변경 또는 펌웨어 기록 중에는 보드 전원을 끄거나 리셋하지 마십시오.
- 업데이트 파일은 반드시 이 앱과 같은 `0x08000000` 링크 주소로 빌드해야 합니다.
- 업데이트 이미지 크기는 256 KiB를 넘을 수 없습니다.
- 새 이미지에 서명 또는 암호학적 무결성 검증은 적용하지 않습니다.
