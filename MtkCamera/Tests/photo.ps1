# SPDX-License-Identifier: BSD-2-Clause-Patent
# Guest only. All pixels are synthetic and stay in memory.
param([ValidateSet('warp','driver')] [string]$ModeName)
$Warp = [int]($ModeName -eq 'warp')
$ErrorActionPreference = 'Stop'
[Environment]::CurrentDirectory = $PSScriptRoot
Add-Type -AssemblyName System.Runtime.WindowsRuntime
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class Photo {
    [DllImport("CameraPhoto.dll")]
    public static extern int Transfer(int warp, int boxed, int correct, [Out] byte[] dst,
                                      uint count, out uint badY, out uint badUV);
    public static int[] Measure(byte[] data) {
        if (data.Length != 1216*684*4) throw new ArgumentException("BGRA size");
        int min = 255, max = 0, edge = 0, green = 0, step = 0;
        for (int x = 8; x < 1208; ++x) {
            int i = (500*1216 + x)*4;
            int lum = (data[i] + 2*data[i+1] + data[i+2] + 2)/4;
            // Compare the flat fields on opposite sides of the neutral edge.
            int j = (180*1216 + x)*4;
            step += (data[j] + 2*data[j+1] + data[j+2] + 2)/4 - lum;
            min = Math.Min(min, lum);
            max = Math.Max(max, lum);
            for (int y = 331; y < 353; ++y) {
                i = (y*1216 + x)*4;
                int d = Math.Max(Math.Abs(data[i] - data[i+1]), Math.Abs(data[i+2] - data[i+1]));
                edge = Math.Max(edge, d);
            }
        }
        for (int i = 0; i < data.Length; i += 991*4)
            if (data[i+1] - data[i] > 70 && data[i+1] - data[i+2] > 70) green++;
        return new int[] { max-min, edge, green, step / 1200 };
    }
}
'@
$tasks = [System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and $_.GetParameters().Length -eq 1
}
$operation = $tasks | Where-Object { $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1' }
$action = $tasks | Where-Object { $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncAction' }
function Wait-Image($Op, [Type]$Result = $null) {
    $method = if ($Result) { $operation.MakeGenericMethod($Result) } else { $action }
    $task = $method.Invoke($null, @($Op))
    if (!$task.Wait(20000)) { $Op.Cancel(); throw 'Imaging timeout' }
    if ($Result) { return ,$task.Result }
}

$streamType = [Windows.Storage.Streams.InMemoryRandomAccessStream,Windows.Storage.Streams,ContentType=WindowsRuntime]
$decoder = [Windows.Graphics.Imaging.BitmapDecoder,Windows.Graphics.Imaging,ContentType=WindowsRuntime]
$transform = [Windows.Graphics.Imaging.BitmapTransform,Windows.Graphics.Imaging,ContentType=WindowsRuntime]
$provider = [Windows.Graphics.Imaging.PixelDataProvider,Windows.Graphics.Imaging,ContentType=WindowsRuntime]
$encoder = [Windows.Graphics.Imaging.BitmapEncoder,Windows.Graphics.Imaging,ContentType=WindowsRuntime]
$bitmap = [Windows.Graphics.Imaging.SoftwareBitmap,Windows.Graphics.Imaging,ContentType=WindowsRuntime]

foreach ($mode in 'raw', 'corrected', 'boxed') {
    $bytes = New-Object byte[] (1216*1026)
    [uint32]$badY = 0
    [uint32]$badUV = 0
    $status = [Photo]::Transfer($Warp, [int]($mode -eq 'boxed'), [int]($mode -ne 'raw'),
                                $bytes, $bytes.Length, [ref]$badY, [ref]$badUV)
    if ($status) { throw ('D3D11 error 0x{0:X8}' -f $status) }
    $buffer = [System.Runtime.InteropServices.WindowsRuntime.WindowsRuntimeBufferExtensions]::AsBuffer($bytes)
    $nv12 = $bitmap::CreateCopyFromBuffer($buffer, 'Nv12', 1216, 684, 'Ignore')
    $rgb = $bitmap::Convert($nv12, 'Bgra8', 'Ignore')
    $stream = $streamType::new()
    try {
        $writer = Wait-Image ($encoder::CreateAsync($encoder::JpegEncoderId, $stream)) $encoder
        $writer.SetSoftwareBitmap($rgb)
        Wait-Image ($writer.FlushAsync())
        $stream.Seek(0)
        $reader = Wait-Image ($decoder::CreateAsync($stream)) $decoder
        if ($reader.PixelWidth -ne 1216 -or $reader.PixelHeight -ne 684) { throw 'JPEG dimensions' }
        $op = $reader.GetPixelDataAsync('Bgra8','Ignore',$transform::new(),'IgnoreExifOrientation','DoNotColorManage')
        $pixels = Wait-Image $op $provider
        $spread, $edge, $green, $step = [Photo]::Measure($pixels.DetachPixelData())
        "PHOTO $mode Y=$badY UV=$badUV spread=$spread edge=$edge green=$green step=$step"
    } finally {
        $stream.Dispose()
        $rgb.Dispose()
        $nv12.Dispose()
    }
}
