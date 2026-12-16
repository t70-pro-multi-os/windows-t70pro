# T70 Pro Windows ARM64 드라이버 복구

기존 T70 Pro Windows에서 `Start-DriverRecovery.cmd`를 직접 더블클릭하고 관리자 권한을 허용합니다. 실행 중인 작업을 먼저 저장하세요.

Windows는 다음 한 번만 Microsoft 부트 매니저로 복구 WIM을 실행합니다. WinPE가 예약 파일이 있는 Windows 볼륨을 찾고, 현재 절전 세션 여부를 확인한 뒤 드라이버 저장소에 패키지를 추가합니다. 설치된 INF 버전을 확인하면 기기가 원래 Windows 부팅 항목으로 돌아옵니다.

결과는 Windows의 `C:\T70DriverRecovery\status.txt`에, 추가 기록은 같은 폴더의 `repair.log`와 `dism.log`에 남습니다. 기존 Windows의 테스트 서명 설정을 사용하는 T70 Pro용 묶음입니다.

## Windows에 들어갈 수 없을 때

`make-recovery-usb.py`에 기존 복구 묶음과 원본 Windows ARM64 ISO, ARM64 볼륨 검사기, 대상 Windows의 GPT 파티션 ID 및 NTFS 일련번호를 지정하면 복구 USB 파일이 생성됩니다. 생성된 폴더의 내용물을 빈 FAT32 USB의 최상단에 복사하고, UEFI 메뉴에서 USB를 한 번 선택하세요.

WinPE가 해당 Windows 볼륨을 확인하면 복구 USB의 자체 부팅 파일을 비활성화하고 드라이버를 설치합니다. 절전 세션이 남았거나 대상 볼륨이 바뀌면 기기가 종료됩니다. 설치가 시작된 경우 결과는 Windows의 `C:\T70DriverRecovery\usb-status.txt`에 남습니다. USB를 다시 사용하려면 생성한 파일을 다시 복사하세요.
