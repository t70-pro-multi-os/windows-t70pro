# FM 라디오 앱 (`FmRadio.exe`)

Windows에는 FM 수신기 모델도, 기본 FM 앱도 없습니다. 이 앱은 순정 Android의 `com.android.fmradio`(FM 라디오 2.0)가 하던 일을 Windows ARM64에서 합니다.

- 수신기 조작: `MtkFm` 드라이버의 장치 인터페이스(`Windows/MtkFm/MtkFmIo.h`)
- 소리: `MtkAudio`의 녹음 끝점 "FM 라디오"에서 받아 사용자가 고른 출력으로 재생(WASAPI 공유 모드)
- 안테나: 순정과 같이 유선 헤드폰 줄

C로 썼고 C 런타임 없이 운영 체제 DLL(kernel32, user32, gdi32, ole32, shell32, advapi32, comctl32, cfgmgr32, avrt)만 씁니다. 문자열은 한국어 UTF-16 리소스이고, 모니터별 DPI(PerMonitorV2)를 따릅니다.

## 파일

| 파일 | 내용 |
|---|---|
| `FmLogic.c/.h` | 주파수 대역·채널 간격·직접 입력 해석, 신호 막대, RDS 문자 변환, 채널 목록·즐겨찾기, 설정 파일, 소리 고리 버퍼, 끝점 고르기와 헤드폰 판정. 화면과 무관하고 이식 가능 |
| `FmCore.c/.h` | 수신기 제어기: 사용자 동작과 드라이버 사건을 요청 하나씩의 순서로 바꿈(켜기·끄기, 이동, 탐색, 검색, 취소, 리셋 재시도, 오류 문구) |
| `FmFake.c/.h`, `FmTest.c` | 헤더 계약을 그대로 검사하는 가짜 수신기와 시험 |
| `FmDevice.c` | 장치 핸들과 입출력 스레드(요청마다 기한, 기한이 지나면 `CancelIoEx`, 사건 대기 하나를 늘 걸어 둠) |
| `FmAudio.c` | 끝점 목록·알림, 녹음→재생 스레드 |
| `FmApp.c` | 창, 조작, 설정 저장 |
| `FmInstall.c` | `/install`, `/register`, `/uninstall` |
| `FmRadio.rc`, `resource.h`, `FmRadio.manifest` | 한국어 문자열·대화 상자·단축키·버전 정보, 매니페스트 |
| `build.py` | 시험과 빌드 |

## 순정 앱과 비교

순정 기능 목록은 순정 `FMRadio.apk`의 클래스·문자열(주 화면, 즐겨찾기 화면, 서비스, 채널 DB, 녹음기, 공학 모드)에서 뽑았습니다.

넣은 기능:

- 전원 켜기·끄기, 큰 주파수 표시, 한 칸 이동(◀ ▶), 직접 입력(주파수 표시를 누름)
- 탐색(신호 있는 다음 채널, 끝에서 반대쪽으로 넘어감)
- 채널 검색(순정의 "채널 새로고침"): 즐겨찾기와 이름 붙인 채널은 남기고 나머지를 새 결과로 바꿈. 검색하는 동안 듣던 주파수는 그대로
- 채널 목록: 즐겨찾기 추가·삭제, 이름 바꾸기, 목록에서 지우기, "즐겨찾기만" 보기
- RDS: 방송국 이름(PS)과 문자 정보(RT). PS는 채널 목록에도 남음
- 헤드폰 안내: 켜기 전에 확인하고, 뽑으면 끄고 다시 꽂으면 켬. 헤드폰 끝점이 없어 알 수 없으면 안내만 하고 켬
- 모노·스테레오 전환, 음소거, 음량
- 출력 고르기(순정의 이어폰·스피커 전환 대신, Windows의 모든 재생 장치에서 고름)
- 신호 막대(4칸), 스테레오·RDS 표시
- 채널 간격 50·100·200kHz(50kHz는 수신기가 지원할 때만). 순정 기본값과 같은 100kHz가 기본
- 디엠퍼시스 75µs(한국·미주, 기본)와 50µs(유럽·중국·일본) 고르기("더 보기" 메뉴). 순정은 설정 파일에 50µs로 고정되어 있어 국내 방송(75µs)의 고음이 조금 세게 들림
- 수신기 정보, Windows 소리 설정 열기
- 미디어 키(앱 창이 앞에 있을 때)와 키보드 단축키(Ctrl+←/→ 이동, Ctrl+Shift+←/→ 탐색, Ctrl+↑/↓ 음량, Ctrl+M 음소거, Ctrl+D 즐겨찾기, Ctrl+L 주파수 입력, Ctrl+P 전원, F5 검색)
- 터치에 맞춘 큰 단추와 48 DIP 목록 줄, 세로·가로 배치

뺀 기능과 이유:

| 순정 기능 | 이유 |
|---|---|
| 녹음 | 소리가 Windows 녹음 끝점("FM 라디오")이라 Windows의 녹음 앱이나 다른 녹음 프로그램으로 바로 녹음할 수 있음 |
| 알림 막대·잠금 화면 조작 | Windows의 미디어 조작(SMTC)은 WinRT라 C 런타임 없는 Win32 앱에서 쓰지 않음. 창을 최소화해도 재생은 계속됨 |
| 오디오 포커스 | Windows에 같은 개념이 없음. 다른 앱 소리와 섞여 나옴 |
| 공학 모드 | 개발용 화면 |
| 안테나 전환(짧은 안테나↔헤드폰) | `MtkFm`에 짧은 안테나가 없음(`MTK_FM_CAP_SHORT_ANTENNA`를 알리지 않고 안테나 요청도 없음). 드라이버가 나중에 알리면 앱은 헤드폰 없이도 켬 |
| RDS 대체 주파수(AF) | `MtkFm`은 AF 목록(`GET_AF`)만 주고 따라가지는 않음. 목록만 보여 주는 것은 쓸모가 없고, 앱이 따라가려면 신호가 약해질 때마다 다시 맞춰 소리가 끊김 |
| 다른 앱이 보내는 인텐트, 블루투스 헤드셋 처리 | Android 전용 |
| 창을 닫은 뒤 재생 | 창을 닫으면 라디오를 끔(최소화는 계속 재생) |

## 소리 끝점 찾는 규칙 (오디오 작업자가 지킬 것)

1. 녹음 방향 끝점 중 `PKEY_AudioEndpoint_JackSubType`이 `KSNODETYPE_FM_RX`인 것. `MtkAudio`가 "FM 라디오"라는 이름으로 내놓는 끝점입니다.
2. 그런 끝점이 하나도 없을 때만: `MtkAudio` 어댑터(`IConnector::GetDeviceIdConnectedTo`가 `\\?\ACPI#HANA6793#...`)의 녹음 끝점 중 `JackSubType`이 `KSNODETYPE_LINE_CONNECTOR`인 것. Windows가 `KSNODETYPE_FM_RX` 끝점을 만들지 않을 때 `MtkAudio`가 쓰는 대체 분류입니다(`Windows/MtkAudio/FM-AUDIO-PATH.md` 6절).
3. 이름("FM 라디오")은 쓰지 않음. 번역되고 사용자가 바꿀 수 있음.
4. 같은 등급이 여럿이면 끝점 ID가 가장 작은 것. 맞는 끝점이 꺼져 있거나 뽑힌 상태면 그렇다고 알림.

형식은 장치 기본 형식(48kHz 스테레오 16비트 공유 모드)을 그대로 받고, 재생 쪽은 `AUTOCONVERTPCM`으로 출력 장치 형식에 맞춥니다. 끝점은 늘 있고, 수신기가 꺼져 있으면 무음이어야 합니다. 앱은 `POWER On=1`이 성공한 뒤에 녹음을 시작하고, `POWER` 끄기 요청이나 핸들 닫기 전에 녹음을 멈춥니다.
모든 기다림에는 한도가 있습니다. 녹음 스레드가 3초 안에 끝나지 않으면 `POWER` 요청은 그 스레드가 끝나기를 5초까지 더 기다립니다. 장치 제거와 앱 종료 때는 한도가 지나면 핸들을 그대로 닫습니다.

## 헤드폰(안테나) 판정 규칙

모든 끝점(재생·녹음) 중 다음을 모두 만족하는 것을 헤드폰으로 봅니다.

- 형태가 헤드폰·헤드셋(`PKEY_AudioEndpoint_FormFactor` 3·5)이거나, `JackSubType`이 `KSNODETYPE_HEADPHONES`·`KSNODETYPE_HEADSET`
- 어댑터가 블루투스·USB·HID·소프트웨어 장치(`BTH`, `USB`, `HID`, `SWD`로 시작)가 아님
- 상태가 사용 중(`ACTIVE`) 또는 뽑힘(`UNPLUGGED`)

그중 하나라도 사용 중이고, 잭 정보(`IKsJackDescription`)가 없거나 아날로그 잭 하나가 연결됨이면 "꽂힘", 모두 뽑힘이면 "없음"입니다. 이런 끝점이 아예 없으면 "모름"이고, 이때는 안내 문구를 보이되 켜는 것을 막지 않습니다.

오디오 작업자에게: `MtkAudio`가 유선 헤드폰(또는 헤드셋) 끝점을 내놓고, 잭에 꽂고 뽑을 때 끝점 상태를 `ACTIVE`·`UNPLUGGED`로 바꾸면(Windows가 `OnDeviceStateChanged`를 보냄) 앱이 따로 손대지 않아도 안내·자동 끄기·다시 켜기가 동작합니다. 폴링은 하지 않습니다. 지금 `MtkAudio`에는 스피커와 내장 마이크뿐이라 판정은 "모름"입니다.

## 드라이버 계약을 쓰는 방식 (`MtkFmIo.h`)

- 버퍼 길이는 헤더에 적힌 그대로 정확히 줍니다(`POWER`·`TUNE`·`SET_AUDIO` 출력 없음, `SEEK` 입력 16·출력 40, `SCAN` 입력 16·출력 264).
- 탐색: `Wrap=1`, 시간 한도 10초. 채널이 없으면(`ERROR_NOT_FOUND`) 또는 한도가 지나면(`STATUS_IO_TIMEOUT`) "다른 채널을 찾지 못했습니다"를 보이고, 수신기는 처음 주파수에 그대로 있습니다.
- 검색: `Up=0`, `Wrap=0`으로 대역 전체를 아래부터, 시간 한도 30초(50kHz 간격이면 60초). 주파수가 바뀌지 않으므로 끝난 뒤 다시 맞추지 않습니다. 채널이 없으면 결과 0개로 성공입니다.
- 입출력 스레드의 기한은 드라이버 한도보다 3초 길어서, 드라이버가 먼저 끝내고 결과를 알립니다.
- `STATUS_INVALID_DEVICE_STATE`(수신기가 꺼짐)와 `STATUS_CONNECTION_RESET`(CONN 재시작)은 둘 다 "수신기가 밑에서 꺼짐"으로 보고, 같은 주파수로 다시 켭니다. 켜진 지 1분이 안 되어 다시 꺼지기가 세 번을 넘으면 끄고 알립니다. `RESET` 사건은 상태를 다시 읽게만 하고, 꺼짐 판단은 상태로 합니다. 그래서 같은 재시작이 실패한 요청과 늦게 온 사건으로 두 번 보여도 한 번만 셉니다.
- 핸들: `ERROR_SHARING_VIOLATION`은 "다른 앱이 사용 중"으로 보고 가끔 다시 엽니다. INF가 대화형 사용자에게 읽기·쓰기를 주므로 `ERROR_ACCESS_DENIED`는 권한 문제로 따로 알리고 다시 시도하지 않습니다.
- 켤 때 `MTK_FM_POWER_DEEMPHASIS_75`는 설정을 따르고, 바꾸면 수신기를 껐다 켭니다. `Generation`이 바뀌면 소리 설정과 RDS를 다시 보냅니다.
- `GET_AF`는 쓰지 않습니다(위 표).

헤더에 더 바랄 것은 없습니다.

## 설치

- 설치 키트에 넣기: `Windows/Setup/make-kit.py --apps <폴더>`. 폴더에 `FmRadio/FmRadio.exe`를 둡니다. Setup 뒤 `Program Files\FmRadio`에 복사되고, Setup이 끝날 때 `SetupComplete.cmd`가 `FmRadio.exe /register /quiet`로 등록합니다(`Windows/Setup/README.md`).
- 이미 설치된 Windows에서 드라이버와 함께 갱신: `WoaUpdate\Apps\FmRadio\FmRadio.exe`에 두고 `Install.cmd`를 실행합니다. 실행 중인 앱을 닫고 `Program Files\FmRadio`에 복사한 뒤 같은 `/register /quiet`로 등록합니다(`Windows/Setup/WoaUpdate/README.md`).
- 손으로: `FmRadio.exe /install`(관리자 권한을 물음) → `Program Files\FmRadio`에 복사하고 등록.
- 등록 = 모든 사용자 시작 메뉴의 "FM 라디오" 바로 가기(앱 ID `MtkFmRadio.App`)와 "설치된 앱" 항목.
- 지우기: "설정 > 앱 > 설치된 앱" 또는 `FmRadio.exe /uninstall`. 설정 파일(`%APPDATA%\FmRadio\settings.txt`)은 남깁니다.

## 빌드와 시험

```sh
python3 Windows/FmRadioApp/build.py [--test-only] [--output-dir 새폴더]
```

- 빌드 잠금을 잡고 돌고, 기기에는 접근하지 않습니다.
- 호스트 시험: `FmLogic`·`FmCore`를 가짜 수신기와 함께 주소·미정의 동작 검사기를 켜고 실행합니다.
- ARM64 시험: 같은 시험을 Windows ARM64 실행 파일로 빌드해 `Windows/test-request.py`(에뮬레이터)로 실행하고, 검사 수가 호스트와 같은지 봅니다. `test-request.py`에는 `unicorn`이 있는 Python이 필요합니다(`MTK_WINDOWS_PYTHON`).
- 앱 빌드 뒤 확인: ARM64 GUI 실행 파일인지, 가져오는 DLL이 위 목록뿐인지, 매니페스트와 한국어 문자열이 들어갔는지, 쓰는 문자열 ID가 다 정의됐는지.

Windows 없이 시험할 수 없는 것: 창과 조작(`FmApp.c`), 장치 입출력 스레드(`FmDevice.c`), WASAPI 녹음·재생과 끝점 알림(`FmAudio.c`), 설치·등록(`FmInstall.c`). 이 부분은 빌드와 정적 검사만 거쳤습니다.

## 기기에서만 확인되는 것

- 실제 `MtkFm` 드라이버의 응답: 오류가 Win32 코드로 위와 같이 바뀌는지(`ERROR_BAD_COMMAND` 22, `ERROR_NETNAME_DELETED` 64, `ERROR_SEM_TIMEOUT` 121, `ERROR_NOT_FOUND` 1168), 사건 순서, 리셋·중지 사건
- 디엠퍼시스 75µs가 실제로 고음을 바꾸는지
- "FM 라디오" 끝점에서 소리가 끊김 없이 나오는지, 지연(목표 30ms, 최대 150ms 버퍼)
- 출력 장치를 바꾸거나 뽑을 때 다시 연결되는지
- 헤드폰 꽂기·뽑기 사건(`MtkAudio`에 헤드폰 끝점이 생긴 뒤)
- 터치 배치와 고해상도 화면에서의 크기
- 설치 키트로 설치할 때 `SetupComplete.cmd`가 실행돼 시작 메뉴에 나오는지
