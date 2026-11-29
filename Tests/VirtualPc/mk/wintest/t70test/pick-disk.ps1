# Test only: the blank USB disk attached for the test carries serial T70BLANK.
$out = Split-Path -Parent $MyInvocation.MyCommand.Path
Get-Disk | Format-List Number, FriendlyName, SerialNumber, BusType, PartitionStyle, Size, NumberOfPartitions, IsBoot, IsSystem | Out-File "$out\result\disks-detail.txt"
Get-Partition | Format-Table DiskNumber, PartitionNumber, Type, Size, DriveLetter | Out-File -Append "$out\result\disks-detail.txt"
$d = Get-Disk | Where-Object { $_.SerialNumber -like '*T70BLANK*' }
if (@($d).Count -ne 1) { 'none'; exit 1 }
$d.Number
