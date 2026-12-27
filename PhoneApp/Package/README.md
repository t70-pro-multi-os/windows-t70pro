# Windows 통화 연동 패키지

서명한 ARM64 MSIX로 앱을 실행하면 Windows가 앱 ID와 통화 권한을 확인한다. 이 패키지는 기존 `Cellular.exe`를 포함한다. 앱은 내장 모뎀으로 통화하고 Windows에는 현재 통화를 앱 통화 세션으로 알린다.

## 빌드와 설치

[기존 빌드 절차](../RECOVERY.md#build-and-test)로 만든 ARM64 단일 파일 `Cellular.exe`를 사용한다. Windows PowerShell 5.1, Windows SDK의 MakeAppx.exe와 SignTool.exe, 대상 Windows에서 신뢰하는 코드 서명 인증서가 필요하다. 인증서는 개인 키가 포함된 상태로 빌드 PC의 개인 인증서 저장소에 있어야 한다.

```powershell
$packageInputs = @{
    CellularExe = 'C:\out\cellular\app\Cellular.exe'
    CertificateThumbprint = '0123456789ABCDEF0123456789ABCDEF01234567'
    OutputPath = 'C:\out\cellular\Cellular.msix'
}
.\PhoneApp\Package\Pack-Cellular.ps1 @packageInputs
```

예시 thumbprint를 사용할 인증서 값으로 바꾼다. 인증서가 컴퓨터 저장소에 있으면 `-CertificateStore LocalMachine`을 지정한다. 스크립트는 인증서 Subject를 패키지 게시자로 사용한다. 서명을 검증한 뒤에만 출력 파일을 만든다.

대상 PC에서 서명된 `Cellular.msix`를 설치하고 시작 메뉴의 **전화와 메시지**를 실행한다. 기존에 직접 실행한 앱이 알림 영역에 남아 있으면 먼저 그 앱을 완전히 종료한다. 패키지의 시작 메뉴 항목을 실행해야 패키지 ID로 Windows 통화 API를 사용할 수 있다.

## 통화 권한

`voipCall`과 `backgroundVoIP`는 앱의 발신과 수신을 Windows에 알리는 데 사용한다. `runFullTrust` 및 `allowElevation`은 WPF 실행 파일과 기존 관리자 권한 요청에 필요하다. 수신 응답과 마이크 사용은 사용자가 직접 결정한다.

Windows 11 24H2 이상은 `RequestNewOutgoingCallWithOptions`를 사용한다. 이전 Windows는 기존 발신 API를 시도한다. 해당 API의 문서에 표시되는 통화 기록 권한은 이 패키지에서 요청하지 않는다. API 사용이 거부되면 앱에서 오류를 알리고 모뎀 통화는 계속 제어할 수 있다. [통화 API와 권한](https://learn.microsoft.com/en-us/uwp/api/windows.applicationmodel.calls.voipcallcoordinator) · [패키지 권한](https://learn.microsoft.com/en-us/windows/apps/package-and-deploy/app-capability-declarations)

[실기 확인 항목](../RECOVERY.md#windows-phone-service)을 참고한다. 패키지 설치와 PhoneSvc 콜백은 대상 Windows에서 확인이 필요하다.
