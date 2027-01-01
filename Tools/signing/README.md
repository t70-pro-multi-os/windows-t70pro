# 드라이버 시험 서명 (격리 WinPE)

## 빌드부터 업데이트 세트까지 한 번에 (기본)

드라이버를 빌드하면 곧바로 서명해 설치할 수 있는 WoaUpdate 세트로 만든다.
맥에서 아래 명령 하나로 빌더 빌드, 서명(아래 `sign-hvf.py`, 태블릿이 이미 신뢰하는
시험 CA), `index-update.py` 색인과 검사를 차례로 한다. `--tablet`을 주면 태블릿
공유 파티션에 복사하고 그 자리에서 `Files.sha256`을 검사한다.

```sh
python3 Windows/Setup/build-signed-update.py --name t70-woaupdate-YYYYMMDD \
  --iso <Windows 11 ARM64 ISO> --sign-dir <인증서 폴더> [--tablet phablet@ubuntu-phablet]
```

microSD에 Windows를 이미 설치한 기기는 위 명령에 `--sd-protection`을 추가하면
MtkUfs와 EmuTpmNv만 묶는다. 이 두 드라이버용 `Install.cmd`는 CPU 전원 정책과
그래픽·시계 설정 단계를 건너뛴다. TPM 시작에는 PRM을 승인하는 펌웨어도 필요하다.

그래픽 쌍(`maliwddm`, `mtkvcu`)은 이 저장소의 하위 모듈 `wddm-mali-g52`에서 함께
빌드하고 시작·인계 검사를 거쳐 넣는다. 하위 모듈이나 Mesa 입력(`~/out/mesa-umd`,
`~/work/mesa-umd`, 그 저장소의 RECOVERY.md. 검토한 Vulkan 빌드는
`~/out/mesa-umd/inputs/vulkan-arm64`)이 없으면 세트를 만들지 않고 멈춘다. 빌드
번호는 알려진 가장 큰 번호의 다음이며 `--gpu-build`로 바꾼다. 이미 만든 꾸러미는 두
폴더가 든 디렉터리를 `--gpu-drivers`로 준다. 두 꾸러미도 이 프로젝트의 인증서로 서명한다.

GNSS 꾸러미의 순정 파일(`libmnl.so`, `MNL_Config.xml`)은 순정 vendor_a 이미지에서
꺼내 SHA-256을 확인한다. 이미지 위치는 `--stock-vendor`로 바꾼다. 세트 이름과
출처는 `Set.txt`에 들어가고 설치기가 보여 준다.

결과는 빌더의 `~/out/<name>/WoaUpdate`와 `build-report.json`(커밋, 패키지 버전)이다.
빌드 중간물과 서명 작업 폴더는 성공하면 지우고, 실패하면 원인 확인용으로 남긴다.
아래는 이 명령이 쓰는 단계와 새 CA로 서명하는 옛 방법이다.

### 그래픽 드라이버의 페이지 해시

`maliwddm`과 `mtkvcu`의 PE 파일은 격리 WinPE에서 SignTool `sign /ph`로
서명하고 `verify /pa /v /ph`로 검증한다. PE 인증서의 SHA-256 페이지 해시
항목도 별도로 검사한다. 카탈로그 서명과 카탈로그 구성원 검증은 기존과 같다.
일반 드라이버와 별도 HAL 확장에는 새 옵션을 적용하지 않는다.
`python3 -B Windows/Tools/signing/test-page-hashes.py`는 인증서 없이 실행할 수 있다.

실기 104에서 PlayReady 영상 재생 시 `maliumd.dll`의 페이지 해시를 찾지 못했다는
Code Integrity 3002가 발생했다. 105는 이 누락을 고친 시험 서명본이다.
[SignTool의 페이지 해시](https://learn.microsoft.com/en-us/windows-hardware/drivers/devtest/signtool)와
[보호 미디어 경로의 서명 요건](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/introduction-to-test-signing)은
각각 검증해야 한다. 시험 서명만으로 보호 미디어 인증을 보장할 수 없다.

## 새 시험 CA로 빌더에서 서명

빌더 VM(OrbStack `builder`)에서 Windows 드라이버 패키지 20개를 매번 새 시험 CA로
서명한다. 서명은 네트워크 없는 WinPE 가상 PC 안에서 하고, 개인 키는 그 실행의
`private-signing/`에만 남는다(저장소에 올리지 않는다).

## 작업 폴더 만들기

이 폴더를 저장소 밖(맥 공유 폴더, 예: `~/.tmp/teclast-t70pro/sign-YYYYMMDD`)으로
복사해서 쓴다. 스크립트는 자기 폴더를 작업 폴더로 쓴다.

`inputs/`는 저장소에 없는 Microsoft 파일이라 직접 갖춘다.

| 경로 | 내용 | 구하는 법 |
|---|---|---|
| `inputs/original.wim` | WinPE arm64 26100 (en-US, 이미지 2개, 부팅 2번) | Windows 11 24H2 ARM64 en-US ISO의 `sources/boot.wim` (이미지 구조와 2024-04 빌드 날짜로 판단; 쓰던 파일의 SHA-256 앞자리 6f3a10aab354c9ad) |
| `inputs/original.bcd`, `inputs/boot-tree/` | 같은 ISO의 `boot/`, `EFI/`, `bootmgr.efi`, `boot/bcd` | 같은 ISO |
| `inputs/Tools/` | `signtool.exe`, `Inf2Cat.exe`, `makecat.exe` (arm64) + `import-test-cert.exe` | 앞의 셋은 `Windows/prepare-toolchain.py`가 받는 WDK NuGet(10.0.26100.6584)의 arm64 도구, 마지막은 `build-import-test-cert.sh`로 빌드 |
| `inputs/pe-tools/root/usr/` | arm64 `wimlib-imagex`·`ntfs-3g`·`osslsigncode` 실행 파일과 라이브러리 | Ubuntu arm64(builder)에서 `apt download wimtools libwim15t64 ntfs-3g libntfs-3g89t64 libfuse3-4 osslsigncode` 후 각각 `dpkg -x <deb> inputs/pe-tools/root` |

## 순서

```sh
# 1. 바뀐 드라이버만 빌드 (예: ufs sd) → build2/<대상>/
bash build-set.sh ufs sd
# 2. 빌드 결과의 .inf·.sys 를 share/<패키지>/ 로 복사 (서명 입력은 share/ 뿐)
cp build2/ufs/MtkUfs.inf build2/ufs/MtkUfs.sys share/MtkUfs/
# 3. 이전 출력 지우기
rm -rf stage private-signing signed-drivers scratch.img serviceboot.img transfer.img
# 4. 서명 (약 5분) → signed-drivers/
bash sign.sh
# 5. 확인: signed-drivers/<패키지>/*.inf 의 DriverVer 가 새 판인지
```

USB 파일 전송을 포함할 때는 MtkUsbMtpFunction INF와 T70UsbMtp.exe를
같은 share 패키지에 둡니다. Setup용 MtkUsb와 URS 호스트 패키지가
함께 있으면 동일한 MtkUsb.sys 빌드를 두 패키지에 넣습니다. 서명기는 두
카탈로그에서 같은 서명된 바이너리를 사용합니다.

그다음 `python3 Windows/Setup/make-kit.py --drivers <작업 폴더>/signed-drivers --out <키트>`.

## 이미 설치된 시험 인증서로 맥에서 서명 (`sign-hvf.py`)

태블릿에 이미 들어간 시험 루트(T70ROOT)를 그대로 쓰려면, 새 CA를 만드는 위 순서 대신
맥에서 `sign-hvf.py`를 쓴다. QEMU HVF로 네트워크 없는 WinPE를 띄워 서명하고, PFX가 든
서비스 이미지는 서명이 끝나는 즉시 지운다.

```sh
M=~/OrbStack/builder/home/builder
python3 Windows/Tools/signing/sign-hvf.py \
  --iso <Windows 11 ARM64 ISO> --helper-kit $M/teclast-t70pro/Mu-Silicium/Windows/Setup \
  --drivers-in <미서명 패키지 폴더> --drivers MtkSd MtkSpm ... \
  --tools <signtool·makecat·import-test-cert 폴더> --certs <인증서 폴더> \
  --work <빈 작업 폴더> --out-signed <서명 출력 폴더>
```

`--certs`에는 `T70ROOT.cer`, `T70TEST.cer`, `T70TEST.pfx`, `T70TEST.pass`(HAL 확장은
`T70HALROOT.cer`, `T70HALEXT.cer`, `T70HALEXT.pfx`, `T70HALEXT.pass`도)가 있어야 한다. 이 폴더는 저장소, USB, 태블릿에
두지 않는다. 끝나면 `--work` 폴더를 지운다.
