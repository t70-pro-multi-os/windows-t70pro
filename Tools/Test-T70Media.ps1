# SPDX-License-Identifier: BSD-2-Clause-Patent
# Edge and Windows protection diagnostics. Uses only supported playback APIs.
[CmdletBinding(DefaultParameterSetName='Probe')]
param(
    [Parameter(ParameterSetName='Samples',Mandatory)][switch]$PlaySamples,
    [Parameter(ParameterSetName='Licensed',Mandatory)][string]$PlaybackConfig
)
$ErrorActionPreference='Stop'

function Read-HttpsUri($value) {
    $uri=$null
    if ($value -isnot [string] -or ![Uri]::TryCreate($value,[UriKind]::Absolute,[ref]$uri) -or
        $uri.Scheme -ne 'https' -or !$uri.Host -or $uri.UserInfo -or $uri.Fragment -or
        $uri.HostNameType -notin @([UriHostNameType]::Dns,[UriHostNameType]::IPv4,[UriHostNameType]::IPv6)) {
        throw 'Playback URLs must be absolute HTTPS URLs without user information or fragments.'
    }
    $uri
}

$profile=$null
$connectOrigins=@()
if ($PlaybackConfig) {
    try {
        $inputProfile=Get-Content -LiteralPath $PlaybackConfig -Raw -Encoding UTF8 | ConvertFrom-Json
    } catch {
        throw 'PlaybackConfig must be a readable JSON object.'
    }
    if ($inputProfile -isnot [PSCustomObject] -or $inputProfile.keySystem -cnotin @('PlayReady','Widevine') -or
        $inputProfile.videoContentType -cnotmatch '^video/(mp4|webm); ?codecs="[A-Za-z0-9._-]{1,64}"$' -or
        ($null -ne $inputProfile.requireHardware -and $inputProfile.requireHardware -isnot [bool]) -or
        ($null -ne $inputProfile.encryptionScheme -and $inputProfile.encryptionScheme -cnotin @('cenc','cbcs'))) {
        throw 'PlaybackConfig has an invalid key system, content type, hardware requirement or encryption scheme.'
    }
    $manifest=Read-HttpsUri $inputProfile.manifestUri
    $license=Read-HttpsUri $inputProfile.licenseUri
    $connectOrigins=@($manifest.GetLeftPart([UriPartial]::Authority); $license.GetLeftPart([UriPartial]::Authority))
    foreach ($value in @($inputProfile.mediaOrigins)) {
        if ($null -eq $value) { continue }
        $origin=Read-HttpsUri $value
        if ($origin.AbsolutePath -ne '/' -or $origin.Query) { throw 'mediaOrigins must contain HTTPS origins.' }
        $connectOrigins+=$origin.GetLeftPart([UriPartial]::Authority)
    }
    $profile=[ordered]@{
        manifest=$manifest.AbsoluteUri
        license=$license.AbsoluteUri
        drm=$inputProfile.keySystem
        videoContentType=$inputProfile.videoContentType
        requireHardware=[bool]$inputProfile.requireHardware
        encryptionScheme=$inputProfile.encryptionScheme
    }
}
if ($PlaySamples) {
    $connectOrigins=@('https://storage.googleapis.com','https://proxy.uat.widevine.com','https://test.playready.microsoft.com')
}
$online=$PlaySamples.IsPresent -or ($null -ne $profile)

$edge=@("$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe",
        (Join-Path ([Environment]::GetFolderPath('ProgramFilesX86')) 'Microsoft\Edge\Application\msedge.exe')) |
      Where-Object { Test-Path -LiteralPath $_ -PathType Leaf } | Select-Object -First 1
if (!$edge) { throw 'Microsoft Edge not found.' }
$results=New-Object 'System.Collections.Generic.List[string]'
function Record([string]$line) {
    $results.Add($line)
    Write-Host $line
}
Record ('Edge='+[Diagnostics.FileVersionInfo]::GetVersionInfo($edge).ProductVersion)
$trace='HKLM:\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters\maliwddm'
try {
    $build=Get-ItemPropertyValue -LiteralPath $trace -Name Build -ErrorAction Stop
    if ($build -is [int]) { Record ("Mali.Build="+$build) }
} catch { Record 'Mali.Build=unavailable' }
try {
    $pr=[Windows.Media.Protection.PlayReady.PlayReadyStatics,Windows.Media.Protection.PlayReady,ContentType=WindowsRuntime]
    Record ('Windows.HardwareDRM='+$pr::CheckSupportedHardware('HardwareDRM'))
    $type=[Windows.Media.Protection.ProtectionCapabilities,Windows.Media.Protection,ContentType=WindowsRuntime]
    $caps=[Activator]::CreateInstance($type)
    foreach ($sys in 'com.microsoft.playready','com.microsoft.playready.hardware') {
        foreach ($mime in 'video/mp4; codecs="avc1.640028"','audio/mp4; codecs="mp4a.40.2"') {
            Record ($sys+' '+$mime+' '+$caps.IsTypeSupported($mime,$sys))
        }
    }
} catch { Record 'Windows.ProtectionCapabilities=unavailable' }

$html=@'
<!doctype html>
<html lang="ko"><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="referrer" content="no-referrer">
<title>T70 · 보호 영상 확인</title>
<style>
body{background:#101724;color:#edf2fa;font:16px/1.6 "Segoe UI",sans-serif;margin:4vh auto;max-width:920px;padding:0 5vw}
h1{font-size:1.75em;letter-spacing:-.05em;margin-bottom:0}p{color:#b6c2d7;margin:6px 0 18px}
section{padding:15px 0;border-bottom:1px solid #36455f;display:flex;justify-content:space-between;gap:15px}
output{text-align:right;color:#a7bad3}output[data-state=pass]{color:#59e4c3}output[data-state=fail]{color:#ffb987}
video{display:block;background:black;border-radius:8px;width:100%;height:35vh;object-fit:contain}
small{color:#a7bad3}strong{font-weight:600}
</style>
<h1>보호 영상 재생 확인</h1>
<p id="status">이 기기의 Edge에서 사용할 수 있는 형식을 확인합니다.</p>
<div id="screen"></div><main id="results"></main>
<p id="test-scope">보호 콘텐츠의 재생 권한과 화질은 콘텐츠 제공사가 결정합니다.</p>
<small>영상 트랙으로 재생을 확인합니다.</small>
<script>
'use strict';
const online = __ONLINE__;
const profileData = '__PROFILE__';
const profile = profileData ? JSON.parse(new TextDecoder().decode(Uint8Array.from(atob(profileData), c=>c.charCodeAt(0)))) : null;
const root = document.querySelector('#results');
const statusLine = document.querySelector('#status');
const screenArea = document.querySelector('#screen');
const rows = new Map();
const standard = 'com.microsoft.playready';
const recommendation = 'com.microsoft.playready.recommendation';
const widevine = 'com.widevine.alpha';
const avc = 'video/mp4; codecs="avc1.4d401f"';
const high = 'video/mp4; codecs="avc1.640028"';
const aac = 'audio/mp4; codecs="mp4a.40.2"';
const samples = [
  {id:'WV',name:'Widevine', key:widevine, width:1920,
   mpd:'https://storage.googleapis.com/shaka-demo-assets/sintel-widevine/dash.mpd',
   server:'https://proxy.uat.widevine.com/proxy'},
  {id:'PR',name:'PlayReady CENC',key:standard, width:1280,
   mpd:'https://test.playready.microsoft.com/media/profficialsite/tearsofsteel_4k.ism/manifest.mpd',
   server:'https://test.playready.microsoft.com/service/rightsmanager.asmx?PlayRight=1&UseSimpleNonPersistentLicense=1'},
  {id:'CBCS',name:'PlayReady CBCS',key:standard, width:1920,
   mpd:'https://test.playready.microsoft.com/media/dash/APPLEENC_CBCS_BBB_1080p/1080p.mpd',
   server:'https://test.playready.microsoft.com/service/rightsmanager.asmx?PlayRight=1&UseSimpleNonPersistentLicense=1'}
];
function show(key,label,value,state) {
  if(!rows.has(key)) {
    const section=document.createElement('section'), title=document.createElement('strong'), output=document.createElement('output');
    title.textContent=label; section.append(title,output); root.append(section); rows.set(key,output);
  }
  const field=rows.get(key); field.textContent=value; field.dataset.state=state||'';
}
async function report(group,result) {
  if(!/^[a-zA-Z0-9_.-]{1,28}$/.test(group)||!/^[a-zA-Z0-9_.=-]{1,156}$/.test(result)) return;
  try{await fetch('./result/'+group+'/'+result,{cache:'no-store',credentials:'omit',redirect:'error'})}catch(e){}
}
function limited(task,ms){
  let timer;
  return Promise.race([task,new Promise((_,reject)=>{timer=setTimeout(()=>reject(new Error('Timeout')),ms)})])
    .finally(()=>clearTimeout(timer));
}
function code(e){
  if(e && Number.isInteger(e.code) && e.code>=1000) return 'Shaka'+e.code;
  if(e && e.message==='Timeout') return 'Timeout';
  return e && /^[A-Za-z]+Error$/.test(e.name) ? e.name : 'Error';
}
async function capability(key) {
  try {
    const cfg={initDataTypes:['cenc'],sessionTypes:['temporary'],
               audioCapabilities:[{contentType:aac}],videoCapabilities:[{contentType:avc},{contentType:high}]};
    const access=await limited(navigator.requestMediaKeySystemAccess(key,[cfg]),8500);
    const media=access.getConfiguration();
    return media.videoCapabilities.length>0 && media.audioCapabilities.length>0 ? 'available':'incomplete';
  } catch(e){return code(e)}
}
async function licensedCapability(sample,key) {
  try {
    const video={contentType:sample.videoContentType,robustness:sample.robustness};
    if(sample.encryptionScheme)video.encryptionScheme=sample.encryptionScheme;
    const cfg={initDataTypes:['cenc'],sessionTypes:['temporary'],videoCapabilities:[video]};
    const access=await limited(navigator.requestMediaKeySystemAccess(key,[cfg]),8500);
    const supported=access.getConfiguration().videoCapabilities||[];
    return access.keySystem===key && supported.some(x=>x.contentType===video.contentType &&
      (!video.robustness||x.robustness===video.robustness) &&
      (!video.encryptionScheme||x.encryptionScheme===video.encryptionScheme))?'available':'incomplete';
  } catch(e){return code(e)}
}
async function playerLibrary(){
  const s=document.createElement('script');
  s.crossOrigin='anonymous';
  s.integrity='sha384-IyQR+VdNpWLBkJBYY+Hlf2F6GinjIZHMFKfzFSOKhKiiJHaYP9wvYIV0kWQrQBvR';
  s.src='https://ajax.googleapis.com/ajax/libs/shaka-player/4.16.12/shaka-player.compiled.js';
  await limited(new Promise((yes,no)=>{s.onload=yes;s.onerror=()=>no(new Error());document.head.appendChild(s)}),18000);
  shaka.polyfill.installAll();
  if(!shaka.Player.isBrowserSupported()) throw new Error();
}
async function play(sample,key) {
  const tag=sample.id+'Video', label=sample.licensed?sample.name:sample.name+' · H.264';
  const v=document.createElement('video');
  v.muted=true; v.playsInline=true; v.disablePictureInPicture=true;
  screenArea.replaceChildren(v);
  const p=new shaka.Player();
  let timer, failure=0, frames=0, updated=false, stage='attach', ended=false, segments=0;
  let codedWidth=0, codedHeight=0, keyState='none', ksys=false, codec='unknown';
  function track(){
    const t=p.getVariantTracks().find(x=>x.active);
    if(t){
      codedWidth=t.width||0; codedHeight=t.height||0;
      codec=(t.videoCodec||'unknown').split('.')[0];
    }
    ksys=p.keySystem()===key||(!sample.licensed&&p.keySystem()===sample.key);
    if(typeof p.getKeyStatuses==='function'){
      // Record only standardized status names. Never report identifiers.
      const known=['usable','expired','status-pending','output-restricted','output-downscaled','internal-error','released'];
      const statusMap=p.getKeyStatuses();
      const states=statusMap instanceof Map?[...statusMap.values()]:Object.values(statusMap||{});
      keyState=states.includes('usable')?'usable':states.find(x=>known.includes(x))||'none';
    }
  }
  p.addEventListener('segmentappended',()=>{segments++});
  p.addEventListener('error',e=>{if(e.detail.severity===2)failure=e.detail.code});
  p.addEventListener('drmsessionupdate',()=>{updated=true});
  show(tag,label,'재생 확인 중');
  async function run(){
    await p.attach(v);
    const cfg={abr:{enabled:false},manifest:{disableAudio:true,disableText:true,disableThumbnails:true,retryParameters:{maxAttempts:2}},
      drm:{servers:{[sample.key]:sample.server},preferredKeySystems:[key],retryParameters:{maxAttempts:2}},
      preferredVideoCodecs:[sample.codec||'avc1'],
      streaming:{bufferingGoal:6,rebufferingGoal:2,retryParameters:{maxAttempts:2}}};
    if(key!==sample.key){
      cfg.drm.keySystemsMapping={[sample.key]:key};
      cfg.drm.servers[key]=sample.server;
    }
    if(sample.width)cfg.restrictions={minWidth:sample.width,maxWidth:sample.width};
    if(sample.robustness)cfg.drm.advanced={[key]:{videoRobustness:[sample.robustness]}};
    if(!p.configure(cfg)) throw new Error();
    if(sample.licensed){
      const license=new URL(sample.server).href;
      p.getNetworkingEngine().registerRequestFilter((type,request)=>{
        if(type===shaka.net.NetworkingEngine.RequestType.LICENSE &&
           (p.keySystem()!==key||!request.uris.length||request.uris.some(uri=>new URL(uri).href!==license)))
          throw new Error('UnexpectedLicenseRequest');
      });
    }
    stage='manifest';
    await p.load(sample.mpd,0,'application/dash+xml');
    if(ended)return;
    track();
    stage='play';
    const onFrame=()=>{if(!ended){frames++;v.requestVideoFrameCallback(onFrame)}};
    if(v.requestVideoFrameCallback)v.requestVideoFrameCallback(onFrame);
    await v.play();
    if(ended)return;
    stage='frames';
    await new Promise((yes,no)=>{
      timer=setInterval(()=>{
        if(failure)return no({code:failure});
        const q=v.getVideoPlaybackQuality();
        const count=v.requestVideoFrameCallback?frames:q.totalVideoFrames-q.droppedVideoFrames;
        if(v.currentTime<6||count<30)return;
        track();
        const expected=sample.licensed ? codedWidth>0 && keyState==='usable' : codedWidth===sample.width;
        if(v.videoWidth && expected && updated && v.mediaKeys && ksys)yes();
      },180);
    });
    const q=v.getVideoPlaybackQuality();
    const count=v.requestVideoFrameCallback?frames:q.totalVideoFrames-q.droppedVideoFrames;
    const data=codedWidth+'x'+codedHeight;
    show(tag,label,'재생 성공 · '+data+' · '+count+'프레임','pass');
    await report(tag,'pass.'+data+'.display='+v.videoWidth+'x'+v.videoHeight+'.codec='+codec+'.frames='+count+'.dropped='+q.droppedVideoFrames+'.timeMs='+Math.round(v.currentTime*1000));
  }
  try{await limited(run(),52000)}
  catch(e){
    try { track(); } catch(ignored) {}
    const error=failure?'Shaka'+failure:code(e);
    await report(tag+'Status','cdm='+Number(ksys)+'.keys='+keyState+'.width='+codedWidth+'.codec='+codec+
      '.decoded='+v.getVideoPlaybackQuality().totalVideoFrames);
    show(tag,label,'확인 실패 · '+stage+' · '+error+' · '+keyState,'fail');
    await report(tag,'unconfirmed.'+stage+'.'+error+'.session='+Number(updated)+'.frames='+frames+
      '.ready='+v.readyState+'.segments='+segments+'.bufferMs='+Math.round((v.buffered.length?v.buffered.end(0):0)*1000)+
      '.w='+v.videoWidth+'.err='+(v.error?v.error.code:0)+'.visible='+Number(!document.hidden));
  }finally{
    ended=true;clearInterval(timer);v.pause();
    try{await limited(p.destroy(),3900)}catch(e){}
    v.remove();
  }
}
async function main(){
  if(!window.isSecureContext || !navigator.requestMediaKeySystemAccess || !window.MediaSource) {
    await report('Browser','missingEMEorMSE'); throw new Error();
  }
  if(profile){
    const key=profile.drm==='PlayReady'?recommendation:widevine;
    const sample={
      id:'Licensed', name:profile.drm+' 보호 영상', licensed:true,
      key:profile.drm==='PlayReady'?standard:widevine, mpd:profile.manifest, server:profile.license,
      videoContentType:profile.videoContentType,
      codec:profile.videoContentType.split('"')[1].split('.')[0],
      encryptionScheme:profile.encryptionScheme,
      robustness:profile.requireHardware?(profile.drm==='PlayReady'?'3000':'HW_SECURE_ALL'):''
    };
    document.querySelector('#test-scope').textContent=profile.requireHardware?
      '지정한 영상에서 하드웨어 보호 수준을 요구합니다.':'지정한 영상과 라이선스의 보호 조건을 사용합니다.';
    const available=await licensedCapability(sample,key);
    await report('LicensedEME',available);
    if(available!=='available'){
      show('LicensedVideo',sample.name,'요구한 보호 경로 미확인 · '+available,'fail');
      await report('LicensedVideo','unavailable');
      return;
    }
    await playerLibrary();
    await play(sample,key);
    return;
  }
  const media=[avc,high,aac].map(type=>MediaSource.isTypeSupported(type));
  show('MSE','H.264 / AAC', media.every(Boolean)?'지원':'일부 미지원',media.every(Boolean)?'pass':'fail');
  await report('MSE','avc720='+Number(media[0])+'.avc1080='+Number(media[1])+'.aac='+Number(media[2]));
  const support={};
  for(const [name,key] of [['Widevine',widevine],['PlayReady',standard],['PlayReadyRec',recommendation]]){
    support[key]=await capability(key);
    const ok=support[key]==='available';
    show(name,name+' EME',ok?'지원':support[key],ok?'pass':'fail');
    await report(name,support[key]);
  }
  if(!online)return;
  statusLine.textContent='시험 영상을 재생합니다. 검사가 끝날 때까지 이 창을 열어 두세요.';
  await playerLibrary();
  for(const sample of [samples[1],samples[0],samples[2]]){
    const key=sample.key===standard && support[standard]!=='available' && support[recommendation]==='available'?recommendation:sample.key;
    if(support[key]==='available')await play(sample,key);
    else{show(sample.id+'Video',sample.name+' · H.264','보호 방식 미확인','fail');await report(sample.id+'Video','unavailable')}
  }
}
main().then(()=>{
    const confirmed=[...rows.entries()].filter(([name,field])=>name.endsWith('Video')&&field.dataset.state==='pass');
    statusLine.textContent=online ? '보호 영상 '+confirmed.length+'개 재생 성공 · 전체 '+(profile?1:samples.length)+'개' : '지원 여부를 확인했습니다.';
})
  .catch(async e=>{statusLine.textContent='검사를 완료하지 못했습니다. 브라우저 지원과 네트워크 연결을 확인하세요.';await report('Browser',code(e))})
  .finally(()=>report('Done','1'));
</script></html>
'@
$encodedProfile=if ($profile) { [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes(($profile | ConvertTo-Json -Compress))) } else { '' }
$html=$html.Replace('__ONLINE__',$online.ToString().ToLowerInvariant()).Replace('__PROFILE__',$encodedProfile)
$utf8=New-Object System.Text.UTF8Encoding($false)
$body=$utf8.GetBytes($html)
# Bind only to loopback, on a new port, with a single unguessable path. The
# server has no filesystem mapping, receives no CDM messages and never proxies
# a request. The browser communicates directly with the public sample sites.
$listener=[Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback,0)
$listener.ExclusiveAddressUse=$true
$token=[Guid]::NewGuid().ToString('N')
$testStart=Get-Date
$listener.Start(4)
$seen=@{}
try {
    $port=$listener.LocalEndpoint.Port
    $uri="http://127.0.0.1:$port/$token/"
    $timeout=if ($PlaySamples) { 240 } elseif ($profile) { 95 } else { 42 }
    $clock=[Diagnostics.Stopwatch]::StartNew()
    Start-Process -FilePath $edge -ArgumentList "--app=$uri"
    while (!$seen.ContainsKey('Done') -and $clock.Elapsed.TotalSeconds -lt $timeout) {
        if (!$listener.Pending()) { Start-Sleep -Milliseconds 80; continue }
        $client=$listener.AcceptTcpClient()
        try {
            $client.ReceiveTimeout=1600
            $client.SendTimeout=1600
            $stream=$client.GetStream()
            $buf=[byte[]]::new(8192)
            $used=0
            do {
                $got=$stream.Read($buf,$used,$buf.Length-$used)
                if ($got -eq 0) { break }
                $used+=$got
                $head=[Text.Encoding]::ASCII.GetString($buf,0,$used)
            } while ($used -lt $buf.Length -and !$head.Contains("`r`n`r`n"))
            if (!$used -or !$head.Contains("`r`n`r`n") -or $head -notmatch "(?im)^Host: 127[.]0[.]0[.]1:$port`r?$") { continue }
            $request=$head.Split("`r")[0]
            $status='404 Not Found'
            $data=[byte[]]::new(0)
            if ($request -ceq "GET /$token/ HTTP/1.1") {
                $status='200 OK'
                $data=$body
            } elseif ($request -cmatch "^GET /$token/result/(MSE|Widevine|PlayReady|PlayReadyRec|WVVideo|PRVideo|WVVideoStatus|PRVideoStatus|CBCSVideo|CBCSVideoStatus|LicensedEME|LicensedVideo|LicensedVideoStatus|Browser|Done)/([a-zA-Z0-9_.=-]{1,156}) HTTP/1[.]1$") {
                $group=$Matches[1];$detail=$Matches[2]
                if (!$seen.ContainsKey($group)) {
                    $seen[$group]=$detail
                    Record ("$group=$detail")
                }
                $status='204 No Content'
            }
            $connect="'self' " + (($connectOrigins | Select-Object -Unique) -join ' ')
            $policy="default-src 'none'; script-src 'unsafe-inline' https://ajax.googleapis.com; connect-src $connect; media-src blob:; style-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none'; form-action 'none'"
            $headers="HTTP/1.1 $status`r`nContent-Type: text/html; charset=utf-8`r`nContent-Length: $($data.Length)`r`nConnection: close`r`nCache-Control: no-store`r`nReferrer-Policy: no-referrer`r`nX-Content-Type-Options: nosniff`r`nContent-Security-Policy: $policy`r`n`r`n"
            $headerBytes=[Text.Encoding]::ASCII.GetBytes($headers)
            $stream.Write($headerBytes,0,$headerBytes.Length)
            if ($data.Length) { $stream.Write($data,0,$data.Length) }
        } catch [System.IO.IOException] {
            # Edge may close a speculative connection without sending a request.
        } finally { $client.Dispose() }
    }
} finally { $listener.Stop() }
if (!$seen.ContainsKey('Done')) { Record 'Browser=timeout' }
if ($online) {
    # Count missing page hash reports in this window. Do not export event
    # contents, paths, account data or unrelated code integrity records.
    try {
        $filter=@{LogName='Microsoft-Windows-CodeIntegrity/Operational';Id=3002;StartTime=$testStart}
        $events=@(Get-WinEvent -FilterHashtable $filter -ErrorAction Stop |
            Where-Object { $_.Message -match '(?i)\\maliumd(?:_arm64|_x64|_x86)?\.dll\b' })
        Record ('Mali.CI3002='+$events.Count)
    } catch {
        if ($_.FullyQualifiedErrorId -like 'NoMatchingEventsFound*') { Record 'Mali.CI3002=0' }
        else { Record 'Mali.CI3002=unavailable' }
    }
}
$report=Join-Path $PSScriptRoot ('T70Media-'+(Get-Date -Format 'yyyyMMdd-HHmmss-fff')+'.txt')
[System.IO.File]::WriteAllLines($report,$results,$utf8)
Write-Host ('Report '+[IO.Path]::GetFileName($report))
if (!$seen.ContainsKey('Done') -or $seen.ContainsKey('Browser')) { exit 2 }
if ($profile -and $seen.LicensedVideo -notlike 'pass.*') { exit 2 }
if ($PlaySamples) {
    if ($seen.WVVideo -notlike 'pass.*' -and $seen.PRVideo -notlike 'pass.*' -and $seen.CBCSVideo -notlike 'pass.*') { exit 2 }
    if ($seen.WVVideo -notlike 'pass.*' -or $seen.PRVideo -notlike 'pass.*' -or $seen.CBCSVideo -notlike 'pass.*') { exit 1 }
}
exit 0
