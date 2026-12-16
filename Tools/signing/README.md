# 드라이버 시험 서명 (격리 WinPE)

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
