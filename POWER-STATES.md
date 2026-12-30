# T70 Pro의 화면 꺼짐, 대기, 최대 절전

2026년 12월 26일 WOA 드라이버 점검. 전원 버튼을 누른 뒤 작업이 사라진 경우에는
먼저 부팅 시각을 확인한다. 같은 부팅 안에서 화면이 돌아왔다면 버튼과 대기 상태를,
새로 부팅됐다면 이전 세션의 마지막 전환과 다음 부팅의 복원 결과를 함께 본다.

## 실기기에서 구분한 네 가지 증상

| 관측 | 판단과 남은 확인 |
|---|---|
| 12월 24일 16시 43분 대기 중 배터리 사용 한도 초과로 자동 최대 절전 진입. Kernel-Power 42의 TargetState와 EffectiveState가 모두 5. 16시 53분 부팅의 Kernel-Boot 16은 `0xC0000001`, 27은 `0x0`. 같은 부팅에 WER가 `0x5C (0x2001, 1, 8, …)` 기록 | 이 회차는 저장 세션 복원에 실패했다. 당시 ARM64 커널 26100.9457의 심벌과 오류 인자를 대조하면 `HalpInterruptReinitialize`에서 8개 논리 프로세서 중 1번을 다시 시작하는 경로와 일치한다. CPU 시작 실패의 하위 원인은 미확정이다. |
| 12월 25일 Sx 전환 다음에 Kernel-Power 41의 SleepInProgress 5, Checkpoint 16 및 새 부팅 기록 | 복원 성공 기록이 없다. 해당 회차의 오류 코드가 없어 24일과 같은 실패라고 단정할 수 없다. |
| 12월 26일 오전 Kernel-Power 41의 ConnectedStandbyInProgress가 참이고 BugcheckCode는 0. 새 부팅 뒤에는 506과 507이 반복됨 | 오전 비정상 종료는 S0 대기 중에 기록됐다. 이후 버튼으로 화면이 돌아온 사례들은 동일 부팅 안의 대기 전환이다. |
| 12월 26일 19시 51분 배터리로 대기, 20시 36분 자동 최대 절전 진입. 22시 52분 새 부팅의 Kernel-Power 41은 BugcheckCode 0, SleepInProgress 5, BootAppStatus 0, Checkpoint 16 | 가상 태블릿에서 저장은 끝나고 복귀가 멈춘 회차와 값이 모두 같다. 가상 태블릿은 Windows에 든 SD 포트 드라이버의 결함 때문에 멈췄다([SD 저장과 복귀](MtkSd/README.md#crash-dump-and-hibernation)). 실기기는 덤프가 남지 않아 같은 원인인지 확인하지 못했다. |

[Microsoft의 HAL 초기화 오류 설명](https://learn.microsoft.com/en-us/windows-hardware/drivers/debugger/bug-check-0x5c--hal-initialization-failed)과
[UEFI S4 메모리 요구사항](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/oem-uefi#hibernation-state-s4-transition-requirements)을 참조한다.
초기 펌웨어에서 나왔던 `0xC0000411`과 `0xC0000221`은 별도로 추적한다.
이 기기의 Windows와 EFI 시스템 파티션은 microSD에 있다. 12월 25일 보관된 boot_b의
SdDxe에서 `PcdSdDxeReadOnly=1`, 26일 비교한 Windows SD용 빌드에서 0을 확인했다.
BIOS 날짜만으로 실기기와 보관본의 일치 여부를 알 수 없다. 부팅 시 SD 쓰기 가능 여부와
Windows 안에서 MtkSd가 최대 절전 파일을 쓰는 동작은 각각 검증해야 한다.

## 12월 30일 최대 절전 보호

실기 Windows 빌드 26300은 06시 55분 배터리 5%의 임계 전환(Event 524) 뒤 S4에
진입했다(Event 42, 상태 5). 07시 15분 새 부팅에서 전원 IRP 타임아웃
DRIVER_POWER_STATE_FAILURE (0x9F, 인자 1 = 3)가 기록됐다. 08시 01분에도 배터리
5%의 임계 전환이 기록됐고 08시 46분 새 부팅으로 이어졌다
(SleepInProgress=5, Checkpoint=16, 중지 코드 기록 없음).
그 뒤 같은 BootId 231에서 S0 대기가 세 차례 해제됐다. 실기의 Windows와 EFI
볼륨은 모두 내장 microSD에 있고, 조회 시 MtkSd 0.2.15.19가 연결돼 있었다.

같은 실기에서 SD 호스트 HANA6792는 제거 정책 1(고정), SafeRemovalRequired=False다.
실제 SD 카드 장치와 그 디스크 장치는 제거 정책 2(정상 제거), SafeRemovalRequired=True다.
카드의 ACPI 경로는 SDC1.SDMM이고, 로드된 DSDT의 _ADR은 8, _RMV는 0이다.
C:의 페이지 파일도 활성 상태였다. 호스트의 고정 여부와 카드 장치의 안전 제거
표시를 각각 조회해야 한다.

연결된 5 V / 2 A PD 전원에서 충전기 ADC는 VBUS 4.7 V와 충전 650 mA를
보고했으나 게이지는 배터리 순방전 617 mA를 보고했다. 소모량이 입력으로 충당되는
양보다 큰 조건에서도 배터리 임계 정책은 계속 필요하다.

[Windows SD 절전 설정](Setup/WoaUpdate/README.md#sleep-with-windows-on-the-built-in-microsd)은
내장 SD에서 실행 중인 Windows에서 Modern Standby 지원을 확인하고 최대 절전과 빠른
시작을 끈다. S4 복구가 검증될 때까지 실패 경로로 들어가는 것을 막는다. 전원이
완전히 끊긴 경우에 RAM의 세션을 디스크에서 복원하려면 S4 복구 수리가 필요하다.

## 화면이 꺼진 뒤 전원 버튼이 늦게 전달되는 경로

실기기 조합은 MtkButtons 0.1.5.18, MtkPmicWake 0.1.0.9, MtkSpm 0.1.2.20이었다.
[PMIC 기록](MtkPmicWake/README.md)에 깨우기 준비 결과 `0x80000011`과 GPIO 차단 상태가
남았고, 버튼 쪽 `KeyDrains`는 0이었다. PMIC 상태 조회가 지원되지 않는다는 결과도 남았다.
이 기록들은 각 단계의 마지막 값이어서 PMIC가 처음 차단된 시각은 알 수 없다.

화면이 꺼지면 기존 드라이버가 20ms 타이머를 중지했다. PMIC 인터럽트도 오지 않으면
이미 저장된 전원 키 입력을 읽을 작업이 없다. 볼륨 키가 KPD 인터럽트를 발생시키면 같은
작업이 두 입력을 읽는다. 실제 기록에는 볼륨 내림과 보관된 전원 키가 같은 시각에
처리된 사례가 있다. 올림과 내림은 서로 다른 버튼 번호로 전달된다.

[MtkButtons 0.1.5.19](MtkButtons/Driver.c)는 화면이 꺼져도 PMIC 인터럽트 전달이
확인되지 않은 동안 200ms 주기로 입력을 확인한다. 인터럽트가 정상일 때는 밀린 쓰기의
재시도가 끝나면 두 타이머 모두 멈춘다. 장치가 D0에서 나갈 때는 두 타이머와 작업을
정지한다. 이 보조 경로는 Windows가 동작하는 동안에만 쓸 수 있다.
[Modern Standby의 전원 버튼 요구사항](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/modern-standby-wake-sources)에 따라
최종적으로 PMIC 인터럽트 자체가 안정적으로 동작해야 한다.

## 상태별 드라이버 검토

| 경로 | 동작과 확인점 |
|---|---|
| GPIO, PMIC, 버튼 | MtkGpio는 화면이 꺼지면 진단 타이머를 멈추고 S0에서 인터럽트 컨트롤러를 유지한다. MtkPmicWake는 원인을 확인할 수 없는 공용 신호를 차단한다. 깨우기 준비 결과, 차단 여부, KeyDrains를 같이 확인한다. |
| 터치, 디스플레이, 카메라 | HimaxTouch는 화면이 꺼지면 유휴 진입을 허용하고 자체 S0 깨우기는 사용하지 않는다. 패널과 어댑터의 전원 상태는 별개다. 카메라 허브는 사용자 연결이 열린 동안 D0 참조를 유지한다. |
| 배터리, 온도, I²C | 배터리와 온도 타이머는 유휴 프로세서를 깨우지 않는다. PMIC 배터리 경보와 RTC 오류는 별도 점검 대상이다. I²C는 D0 종료 시 요청 수락을 막고 전송 엔진을 정지한다. 재시작 중 0x9F는 S4 복원 실패와 따로 분류한다. |
| USB 호스트 및 역할 전환 | MtkUsb는 호스트 D0에서 1ms 고해상도 타이머를 시작하고 정지 시 작업을 비운다. 화면이 꺼진 뒤에도 호스트가 D0에 머무는지와 실제 타이머 실행률을 측정해야 한다. S4 뒤에는 하드웨어 상태 유실 처리를 확인한다. |
| 센서, 오디오 | MtkSensors는 대기 중 깨우기 구독만 남기고 S4 진입을 기억해 복귀 때 허브와 다시 동기화한다. MtkAudio는 D0 이탈 시 스트림과 AFE를 정지하고 복귀 시 플랫폼 전원과 클록을 검사한다. |
| 모뎀, Wi-Fi, Bluetooth, FM, GNSS | MtkMdm은 무선 서비스가 필요하면 S0 유휴 진입을 막지만 S4에서는 전원을 내린다. WLAN과 Bluetooth는 공용 연결 칩 사용권과 재초기화 순서를 확인한다. FM과 GNSS는 D0 이탈 시 타이머를 정지한다. |
| SD, UFS, CPU | [SD 저장과 복귀](MtkSd/README.md#crash-dump-and-hibernation)는 일반 D3 복귀와 다르다. 펌웨어 재시작으로 무효가 된 전원 사용권을 처리하고 카드를 다시 식별한다. 내부 UFS 전원 시험은 SD 복원 검증을 대신할 수 없다. CPU 복귀는 부팅 시 코어 수와 별도로 확인한다. |

## 무선 연결 대기

Wi-Fi와 셀룰러 드라이버는 수신으로 Windows를 깨우는 Dx 동작을 제공하기 전까지
Directed PoFx의 강제 장치 전원 전환에서 제외한다. Wi-Fi에서 이 전환은 WCN 사용권을
놓아 연결을 정지시키며, 모뎀의 일반 S0 유휴를 막는 라디오 참조는 강제 전환에
적용되지 않는다. 셀룰러 부모와 두 실행기의 공용 INF에 같은 설정을 둔다.
이 설정은 장치별이다. Windows가 선택한 대기 중 네트워크 정책은 계속 적용된다.

실기에서는 동일 부팅 안의 Kernel-Power 172·506·507과 각 장치의 D0 종료를 대조한다.
Wi-Fi는 MtkWlanDiag의 시작 횟수와 연결 상태를, 셀룰러는 MtkMdmD0Entries와
MtkMdmLastPowerAction 및 SIM 망 등록 상태를 절전 전후로 확인한다. 절전 중 수신
깨우기는 별도 검증 대상이다.

## 검증 범위

[회귀 시험](MtkButtons/DriverTest.c)의 `TestDisplayOffPowerKey`는 수정 전 전원 키 단독 입력에서
실패했다. 수정 후에는 짧은 누름, 늦은 인터럽트 중복 방지, PMIC 표본 읽기 실패와 회복,
전달 재시도, 볼륨 단독 입력, D0 종료와 재진입을 ARM64 모의 환경에서 확인했다.
[KMDF 타이머의 절전 특성](https://learn.microsoft.com/en-us/windows-hardware/drivers/wdf/using-timers#no-wake-timers) 때문에
보조 타이머의 실제 응답 지연과 대기 전력은 기기에서 측정해야 한다.

버튼의 공통 코드 및 ARM64 콜백 시험과 서명 전 빌드를 통과했다. PMIC, SPM, GPIO,
SD, UFS, 전원 필터, CPU, 시스템 타이머, 터치, I²C, 배터리, 온도, 디스플레이,
USB 호스트·장치·역할, 센서, 카메라, 연결 칩, Bluetooth, WLAN, 모뎀, FM, GNSS는
각 구성요소의 기존 시험을 실행했다. 오디오는 전원 경로 검토와 드라이버 빌드를 했다.
모의 시험은 전체 Windows가 잠들고 복원되는 과정을 재현하지 않는다.

실기기 검증 시에는 같은 펌웨어와 드라이버 버전에서 다음을 구분한다.

1. 화면을 끄고 전원 버튼만 짧게 눌러 507 한 건과 전원 입력 한 건을 대조한다.
   볼륨 단독 입력은 별도 회차에서 확인한다. `MtkButtonsDiag`의 0x0800은 PMIC 인터럽트,
   0x1000은 화면 꺼짐, 0x2000은 보조 타이머 동작을 뜻한다.
2. 전원 공급 여부와 USB 호스트 연결 여부를 나누어 대기 소비량을 비교한다.
   PMIC 차단 상태와 보조 타이머 동작 시간도 함께 기록한다.
3. 작업을 저장한 뒤 시험용 창으로 S4 전후 세션이 이어지는지 확인한다.
   Kernel-Power 42와 복귀 기록, Kernel-Boot 16·27, WER 1001을 같은 전환으로 묶는다.
   펌웨어를 변경한 전후의 최대 절전 파일은 같은 조건으로 볼 수 없다.
