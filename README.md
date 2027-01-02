# Teclast T70 Pro용 Windows 11 ARM64 드라이버 · WIP

> **개발 중(WIP)** · Windows 부팅을 확인한 실험용 포트입니다. 설치 전 [실기 검증 현황](#실제-기기에서-확인한-범위)과 복구 절차를 확인하세요.

Teclast T70 Pro **G3D1 · MediaTek Helio G100 (MT6789) · 순정 Android 16 V1.08**을 대상으로 합니다. 이 저장소에는 Windows 드라이버 소스, 설치 USB 제작 도구, 드라이버 업데이트·복구 도구가 있습니다.

**[LK Menu 사전 빌드 받기](https://github.com/t70-pro-multi-os/lk/releases/tag/t70pro-g3d1-20270102)** · [Windows 설치 키트](Setup/README.md) · [드라이버 업데이트](Setup/WoaUpdate/README.md) · [복구](Setup/Recovery/README.md) · [English overview](https://github.com/t70-pro-multi-os)

## 처음 시작한다면

1. **모델과 펌웨어를 확인하세요.** 같은 T70 이름을 쓰는 다른 기종에 이 파일을 사용하지 마세요. 부트로더가 잠금 해제된 기기에서만 사용할 수 있습니다. 원본 파티션을 백업하고 부팅 실패 시 복원할 방법을 확보하세요.
2. **[LK 릴리스의 Assets](https://github.com/t70-pro-multi-os/lk/releases/tag/t70pro-g3d1-20270102)에서 먼저 [`lk_b.img`](https://github.com/t70-pro-multi-os/lk/releases/download/t70pro-g3d1-20270102/lk_b.img)를 받으세요.** GitHub의 `Source code` 압축 파일에는 완성된 부팅 이미지가 들어 있지 않습니다.
3. 아래 표에서 부팅 구성에 맞는 파일을 확인하고 [SHA256SUMS.txt](https://github.com/t70-pro-multi-os/lk/releases/download/t70pro-g3d1-20270102/SHA256SUMS.txt)와 대조하세요. 이 릴리스는 B 슬롯을 Windows에 쓰는 구성입니다.
4. UEFI 부팅 환경을 준비한 뒤 [Windows 설치 안내](Setup/README.md)를 따르세요. [Microsoft Windows 11 Arm64 ISO](https://www.microsoft.com/software-download/windows11arm64), 준비된 설치 키트와 **내용을 지워도 되는 16GB 이상 USB 메모리**가 필요합니다.

### 부팅 파일 선택

| 릴리스 파일 | 담당하는 기능 | 필요한 경우 |
| --- | --- | --- |
| [`lk_b.img`](https://github.com/t70-pro-multi-os/lk/releases/download/t70pro-g3d1-20270102/lk_b.img) | LK 부팅 메뉴와 슬롯 선택 | 이 프로젝트의 B 슬롯 부팅 구성을 준비할 때 |
| [`boot_b.img`](https://github.com/t70-pro-multi-os/lk/releases/download/t70pro-g3d1-20270102/boot_b.img) | Windows Boot Manager와 설치 USB를 시작하는 [Mu-Silicium UEFI](https://github.com/t70-pro-multi-os/Mu-Silicium/tree/t70pro) | Windows 부팅 환경을 준비할 때 |
| [`tee_b.img`](https://github.com/t70-pro-multi-os/lk/releases/download/t70pro-g3d1-20270102/tee_b.img) | 순정 TEE와 함께 들어 있는 OP-TEE | **선택 사항**. 이 릴리스의 LK·UEFI와 함께 OP-TEE 기반 fTPM을 시험할 때만 필요합니다. 기본 에뮬레이션 TPM을 쓴다면 순정 TEE를 유지하세요. |

> [!WARNING]
> **설치와 플래시는 사용자 본인의 판단과 책임으로 진행합니다. 이로 인한 데이터 손실, 부팅 불가, 기기 손상 및 복구 비용은 사용자 본인이 부담합니다.**
>
> 위 표는 파일의 역할을 설명합니다. 세 파일을 순서대로 쓰거나 양쪽 슬롯에 모두 적용하지 마세요. 파티션 구성이 다르면 부팅할 수 없게 됩니다. TPM을 바꾸면 BitLocker 복구 키가 필요할 수 있습니다.
>
> 이 개발용 UEFI는 제조사 서명이 없습니다. 세 이미지 조합의 실기 부팅과 fTPM 동작은 아직 확인되지 않았습니다. [릴리스 검증 내역](https://github.com/t70-pro-multi-os/lk/releases/tag/t70pro-g3d1-20270102)을 먼저 확인하세요.

LK 메뉴를 설치한 기기에서는 부팅 로고 아래 대기 표시가 보일 때 키를 누르세요. 볼륨 키로 이동하고 전원 키로 선택합니다. [메뉴 화면과 동작 설명](https://github.com/t70-pro-multi-os/lk/tree/t70pro-g3d1-20270102)

### 파일 무결성 확인

다운로드한 이미지가 있는 폴더에서 실행하고 각 파일의 해시를 비교하세요.

```powershell
# Windows PowerShell
Get-FileHash -Algorithm SHA256 .\*.img
Get-Content .\SHA256SUMS.txt
```

세 파일을 모두 받았다면 macOS에서는 `shasum -a 256 -c SHA256SUMS.txt`, Linux에서는 `sha256sum -c SHA256SUMS.txt`로 한 번에 검사할 수 있습니다.

## 이미 Windows를 사용 중이라면

드라이버만 갱신할 때는 현재 펌웨어와 호환되는 **WoaUpdate** 세트를 사용하세요. `Install.cmd`, `Certs`, `Drivers`를 같은 폴더에 유지하고 [업데이트 절차](Setup/WoaUpdate/README.md)를 따르세요. 그래픽과 영상 코덱은 짝이 맞는 버전을 사용해야 합니다.

LK 릴리스는 부팅 이미지 묶음입니다. Windows ISO, 완성된 설치 키트, 서명된 WoaUpdate 세트는 포함하지 않습니다. 소스 ZIP만으로는 설치할 수 없습니다.

## 실제 기기에서 확인한 범위

실기 기록은 개발 중인 T70 Pro 한 대에서 수집했습니다. 아래 결과가 공개 브랜치의 모든 조합에서 재현된다는 보장은 없습니다.

| 항목 | 확인한 내용 |
| --- | --- |
| Windows 11 ARM64 | 내장 UFS에서 부팅하고 논리 프로세서 8개를 인식했습니다. 원격 데스크톱으로도 접속했습니다. |
| 저장장치와 응답성 | UFS에서 읽기·쓰기 지연이 간헐적으로 커졌습니다. 탐색기와 잠금 화면의 응답 지연을 조사 중입니다. |
| 그래픽과 영상 | Mali-G57 MC2 그래픽과 영상 디코더 드라이버가 시작됐습니다. 가속 기능별 검증은 진행 중입니다. |
| 셀룰러 SIM 1 | 통신사명과 신호가 표시돼도 서비스 사용 불가가 발생했습니다. 데이터 연결과 대기 중 복귀는 검증 중입니다. |
| **전·후면 카메라, FM 라디오, SIM 2** | **WIP · 실기 미시험**. 장치 관리자에 표시되거나 드라이버가 시작된 것만으로 동작을 판단하지 않습니다. |
| Modern Standby | 전원 전환과 깨우기 경로를 개발 중입니다. 대기 전력과 실제 셀룰러 수신 깨우기는 확인되지 않았습니다. |

## 소스와 기술 문서

| 영역 | 문서 |
| --- | --- |
| UEFI와 장치 정의 | [T70 Pro 보드](https://github.com/t70-pro-multi-os/Mu-Silicium/tree/t70pro/Platforms/Teclast/t70proPkg) · [ACPI 테이블](https://github.com/t70-pro-multi-os/Silicium-ACPI/tree/t70pro/Platforms/Teclast/t70pro) |
| 저장장치와 전원 | [부팅 저장장치](STORAGE-BOOT.md) · [UFS 전원](MtkUfsPower/README.md) · [SD](MtkSd/README.md) · [절전과 복귀](POWER-STATES.md) |
| 그래픽과 멀티미디어 | [Mali-G57 MC2 및 VCU](https://github.com/t70-pro-multi-os/wddm-mali-g52/blob/t70pro/docs/MT6789.md) · [오디오](MtkAudio/README.md) · [카메라](MtkCamera/README.md) |
| 통신과 주변장치 | [셀룰러](MtkWwan/README.md) · [Bluetooth](MtkBtif/README.md) · [USB 역할 전환](MtkUsbRole/README.md) · [센서](MtkSensors/README.md) · [터치](HimaxTouch/README.md) |
| 응용 프로그램 | [전화](PhoneApp/README.md) · [FM 라디오](FmRadioApp/README.md) |

### 개발 환경

공용 하드웨어 코드는 상위 Mu-Silicium 트리에서 읽습니다. Windows 드라이버 저장소는 그 안의 `Windows/`에 두고 GPU 하위 모듈도 초기화합니다.

```sh
git clone --recursive --branch t70pro https://github.com/t70-pro-multi-os/Mu-Silicium.git
cd Mu-Silicium
git clone --recurse-submodules https://github.com/t70-pro-multi-os/windows-t70pro-driver.git Windows
```

ARM64 빌드 도구와 Python 환경을 준비한 다음 Mu-Silicium 루트에서 실행하세요. 아래 예제는 I²C 드라이버를 빌드하고 요청 처리 경로를 모의시험합니다.

```sh
python3 Windows/prepare-toolchain.py
python3 Windows/build.py --test --output-dir "$HOME/out/t70-i2c-check"
```

- [통합 업데이트 빌드](Setup/build-signed-update.py) · [테스트 서명](Tools/signing/README.md) · [가상 PC 시험](Tests/VirtualPc/README.md)
- [이전 구현 기록](https://github.com/t70-pro-multi-os/windows-t70pro-driver/blob/4776754fb14d039d5623e18fe7a6ff901596a3ff/README.md#구현)에는 레지스터와 초기 이식 실험의 상세 내용이 남아 있습니다. 당시의 경로와 지원 상태는 현재와 다를 수 있습니다.

문제를 제보할 때는 기기 리비전, 펌웨어와 드라이버 버전, 부팅 매체, 재현 순서, 화면에 표시된 오류를 적어 주세요. 공개 로그에서는 계정, 전화번호, 기기·SIM 식별자와 인증 정보를 지워 주세요.

[라이선스 및 외부 구성요소](LICENSES.md)
