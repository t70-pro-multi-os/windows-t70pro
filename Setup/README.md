# 태블릿 Windows 설치 키트

마이크로소프트 공식 Windows 11 ARM64 ISO에 이 키트의 드라이버만 더해 태블릿 설치 메모리를 만듭니다.
ISO는 받은 그대로 쓰며, 언어도 받은 ISO를 따릅니다. 한국어 ISO로 만들면 설치 화면과 설치된 Windows 모두 한국어이고, 한글 입력기도 기본으로 들어 있습니다.

## 준비물

- 태블릿: Mu-Silicium 펌웨어가 설치된 상태
- 16GB 이상 USB 메모리: 전부 지워집니다
- Windows 11 ARM64 ISO: <https://www.microsoft.com/software-download/windows11arm64> 에서 원하는 언어로 받습니다
- 이 키트: 폴더 구조를 바꾸지 마세요. 스크립트가 `SHA256SUMS.txt`로 키트 파일을 확인합니다

## 1. 설치 메모리 만들기

### Windows

1. USB를 꽂습니다.
2. 시작 메뉴에서 "터미널"을 오른쪽 클릭하고 "관리자 권한으로 실행"을 고릅니다.
3. 키트 폴더에서 아래를 실행합니다.

```
.\make-usb.cmd
```

ISO 경로와 USB 디스크 번호를 물어봅니다. 미리 지정하려면 `.\make-usb.cmd -Iso C:\경로\Win11_arm64.iso -Disk 3` 처럼 실행합니다.
따로 설치할 프로그램은 없습니다.

### macOS

```
brew install wimlib qemu
diskutil list                      # USB 디스크 이름 확인 (예: /dev/disk4)
python3 make-usb.py --iso ~/Downloads/Win11_arm64.iso --disk /dev/disk4
```

### Linux

```
sudo apt install wimtools qemu-system-arm qemu-efi-aarch64 dosfstools   # 배포판 패키지 이름은 다를 수 있음
lsblk                                  # USB 디스크 이름 확인 (예: /dev/sdb)
sudo python3 make-usb.py --iso ~/Downloads/Win11_arm64.iso --disk /dev/sdb
```

세 방법 모두 디스크 이름이나 번호를 다시 입력해야 지우기 시작합니다.

macOS와 Linux에는 드라이버를 Windows 이미지에 넣는 도구(DISM)가 없습니다. 그래서 스크립트가 ISO 안의 Setup 이미지(boot.wim 2번 이미지, Windows PE)를 가상 머신으로 띄우고, 그 안의 DISM으로 넣습니다. 가상 머신은 네트워크 없이 돌고 끝나면 지워집니다. 컴퓨터에 따라 10~40분 걸립니다.
USB나 이동식이 아닌 디스크, 또는 지금 시스템이 쓰는 디스크는 거부합니다.

### 스크립트가 바꾸는 것

모두 USB 메모리 안에서만 바뀌고, ISO 파일 자체는 건드리지 않습니다.

| 바뀌는 것 | 이유 |
|---|---|
| USB를 FAT32 파티션 하나로 다시 만듦 | 태블릿 펌웨어가 FAT32를 읽음 |
| `sources\install.wim`을 `install.swm`, `install2.swm`으로 나눔 | FAT32는 4GB 넘는 파일을 담지 못함. Windows Setup이 나눈 파일을 그대로 읽음 |
| `sources\boot.wim`(Setup 부팅 이미지)의 드라이버 저장소에 태블릿 드라이버를 넣음(DISM) | 설치 메모리가 태블릿의 USB 단자 뒤에 있어서, Setup이 메모리를 읽기 전에 드라이버가 먼저 올라와야 함. 드라이버 저장소에 있으면 Windows PE가 부팅하면서 플러그 앤 플레이가 자동으로 올림 |
| 같은 이미지에 `\WOA` 폴더와 `winpeshl.ini` 추가, 드라이버 인증서 신뢰, Windows 11 요구 사항 검사 끔, 중지 코드의 인자 표시, 하드웨어 시계를 UTC로 읽게 함(`RealTimeIsUniversal`) | Setup을 그대로 실행한 뒤, 설치된 Windows가 첫 시작 전에 시험 서명 드라이버를 쓸 수 있게 준비함(아래 4번). 태블릿에 TPM이 없음. 파란 화면에 원인 값 4개가 나오게 함. 태블릿의 하드웨어 시계는 UTC인데 Windows는 기본으로 지역 시간으로 읽음 |
| 키트에 드라이버가 아닌 프로그램(FM 라디오 등)이 있으면 같은 이미지의 `\WOA\Apps`에 넣음 | Setup 뒤 설치된 Windows의 `Program Files`에 복사해 두고, Setup이 끝날 때 등록함(아래 4번) |
| `efi\microsoft\boot\bcd`의 Setup 항목에 시험 서명을 켬 | 드라이버가 마이크로소프트 서명이 아닌 시험 서명이라서 |

끝나면 쓴 내용을 전부 다시 읽어 ISO와 비교한 뒤 마칩니다.

### 전체 Windows에서 USB 역할 전환과 파일 전송 사용

`T70_WINDOWS_URS_AUTO=1`로 빌드한 펌웨어는 `--boot-b`에 한 번 지정합니다. Setup은 USB0으로 시작합니다. 역할 드라이버가 포함된 경우 Setup은 설치된 Windows의 EFI 볼륨에 표식을 기록합니다. 기본 ARM64 EFI 로더가 없으면 Windows 부트 매니저를 그 경로에 복사합니다. 해당 볼륨에서 Windows 부트 매니저를 불러올 때 펌웨어가 URS를 선택합니다.

설치 키트를 만들 때 '''+chr(96)+'''--boot-b'''+chr(96)+'''에는 Setup의 USB0 호스트 펌웨어를, '''+chr(96)+'''--windows-boot-b'''+chr(96)+'''에는 전체 Windows용 '''+chr(96)+'''T70_WINDOWS_URS=1'''+chr(96)+''' 펌웨어를 지정합니다. 키트에는 두 이미지의 해시와 ACPI 대조 결과가 들어갑니다. 전체 Windows 부팅에는 키트의 '''+chr(96)+'''windows-boot_b.img'''+chr(96)+''' 프로필이 필요합니다. 키트의 두 펌웨어 파일은 각 부팅 단계에 대응하는 자료입니다.

전체 Windows 프로필을 선택한 키트에는 서명된 커넥터, 역할 컨트롤러와 두 역할 자식 드라이버가 필요합니다. USB 파일 전송을 포함하려면 서명된 '''+chr(96)+'''MtkUsbMtpFunction'''+chr(96)+''' 0.1.0.1 이상도 드라이버 집합에 넣습니다. Setup이 새 Windows의 SYSTEM 하이브에 MTP 구성을 넣고 '''+chr(96)+'''ProgramData\T70Transfer'''+chr(96)+''' 폴더를 준비합니다. 연결한 PC에서 보이는 파일은 이 전송 폴더에 넣어 관리합니다.

## 2. 태블릿에서 설치

1. USB를 꽂고 태블릿을 켭니다. 펌웨어 로고가 뜨는 3초 동안 **볼륨 위** 키를 누르면 부팅 메뉴가 나오고, 여기서 USB를 고릅니다.
2. 드라이버는 Windows PE가 부팅하면서 자동으로 올라오고, 곧바로 Windows 설치 화면이 뜹니다.
   - TPM이 없다는 이유로 Windows 11 요구 사항 화면에서 막히지 않습니다.
   - 코어 수 검사(2개 이상)는 우회할 수 없습니다. 태블릿의 순정 하이퍼바이저(GenieZone)는 코어를 켤 때 PSCI 규약을 어겨서, 그대로면 Windows가 코어를 1개만 켜고 "이 PC에서는 Windows 11을 실행할 수 없음"에서 멈춥니다. 하이퍼바이저를 적재하는 부트로더(lk의 `bl2_ext`)가 적재 직후 이를 고쳐 넘기는 판이어야 합니다(펌웨어 저장소의 `Platforms/Teclast/t70proPkg/Docs/gz-psci-context.md`).
3. 평소처럼 설치합니다. 설치할 위치는 둘 중 하나입니다.
   - **SD 카드:** SD 카드의 할당되지 않은 공간을 고릅니다. 내장 저장소의 Android는 그대로 남습니다.
   - **내장 저장소:** 내장 디스크의 `super`(약 10GB)와 `userdata`를 지운 뒤, 그 자리에 생긴 빈 공간(약 117GB)을 고릅니다.
     - Android 시스템과 그 안의 데이터가 모두 지워집니다. 사진 등은 미리 옮겨 두세요.
     - `super`만 지우면 공간이 모자랍니다. Windows 11은 설치 직후에만 약 16GB를 씁니다.
     - 나머지 내장 파티션(부트로더, 보정값, 모뎀, 부팅 이미지 등)은 "필수"로 표시됩니다. 드라이버가 지우기와 포맷을 거부합니다.
4. Setup이 파일 복사를 마치면, 첫 재시작 전에 설치된 Windows에 태블릿 드라이버와 시험 서명을 자동으로 넣고 다시 시작합니다.
   - 하드웨어 시계를 UTC로 읽게 하는 설정(`RealTimeIsUniversal`)도 함께 넣습니다. 마이크로소프트가 공식 지원한다고 밝힌 설정은 아니지만, 이것이 없으면 시계가 시간대만큼 어긋납니다.
   - USB를 뽑을 필요는 없습니다. 펌웨어가 내부 저장소를 먼저 부팅합니다(내부 우선 부팅이 들어간 펌웨어 기준).
   - 키트에 프로그램이 있으면 이때 `Program Files`에 복사합니다. 첫 로그인 전, Windows가 Setup 끝에 SYSTEM 권한으로 한 번 실행하는 `SetupComplete.cmd`가 프로그램마다 `<이름>.exe /register /quiet`를 실행해 시작 메뉴(모든 사용자)와 "설치된 앱" 목록에 올립니다. 기록은 `C:\Windows\Setup\Scripts\WoaApps.log`에 남습니다.
   - 마이크로소프트 문서에 따르면 OEM 제품 키로 설치하면(Enterprise 제외) `SetupComplete.cmd`가 실행되지 않습니다. 시작 메뉴에 프로그램이 없으면 관리자 권한 터미널에서 `& "C:\Program Files\FmRadio\FmRadio.exe" /register`처럼 직접 등록합니다.
   - 프로그램은 "설정 > 앱 > 설치된 앱"에서 지웁니다.
5. 첫 설정 화면부터는 일반 Windows와 같습니다.
   - 화면 오른쪽 아래의 "테스트 모드" 표시는 시험 서명 드라이버 때문이며 정상입니다.

## 문제가 생기면

- 중간에 멈추면 화면에 이유가 나오고, 키를 누르면 다시 시작합니다.
- 파란 화면이 뜨면 중지 코드와 그 아래 괄호 안의 값 4개를 사진으로 남겨 주세요. 원인을 가리는 데 쓰입니다.
- 기록 파일은 Setup이 끝나거나 닫힌 뒤 USB 메모리 맨 위에 남습니다.
  - `WOA-records.txt`: SD·UFS·USB 드라이버 기록과 시작하지 못한 장치 목록. `Windows/Tools/records/decode-progress.py`로 풉니다
  - `WOA-panther\`: 설치 프로그램 자체의 기록. "이 PC에서는 Windows 11을 실행할 수 없음"처럼 설치 프로그램이 멈춘 이유가 여기 남습니다
  - `WOA-setup.log`: Setup 뒤 준비 단계의 기록
  - `WOA-dism.log`: 설치된 Windows에 드라이버를 넣은 기록
    - 저장소·USB 드라이버만 꼭 들어가야 하고, 다른 드라이버 하나가 안 들어가도 설치는 계속됩니다. 안 들어간 드라이버의 이름은 `WOA-setup.log`와 이 파일에 남습니다.
- Setup 실행 중에는 Shift+F10으로 명령 창을 열 수 있습니다. 같은 기록이 `X:\WOA\WoaSetup.log`에 있습니다.
- Setup을 설치 전에 닫으면 아무것도 바꾸지 않고 다시 시작합니다.

## 알려진 제한

- **보안 부팅:** 드라이버가 시험 서명이라 켤 수 없습니다.
- **TPM:** 태블릿에 없습니다. BitLocker 자동 장치 암호화, TPM을 요구하는 프로그램, 큰 버전 업데이트의 자동 배포는 쓸 수 없습니다.
- **그래픽:** GPU 드라이버가 아직 없어 화면은 CPU로 그립니다.
