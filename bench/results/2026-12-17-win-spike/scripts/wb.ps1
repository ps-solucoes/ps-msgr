# SPDX-License-Identifier: Apache-2.0
$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot
function DiskBytes { (Get-CimInstance Win32_PerfRawData_PerfDisk_LogicalDisk -Filter "Name='C:'").DiskWriteBytesPersec }
foreach ($run in @('idle', 'map', 'idle', 'map-temporary', 'idle')) {
  $b = DiskBytes; $t = Get-Date
  switch ($run) {
    'idle' { Start-Sleep 60 }
    'map' { .\spike.exe wb . 60 0 | Out-Null }
    'map-temporary' { .\spike.exe wb . 60 1 | Out-Null }
  }
  $s = ((Get-Date) - $t).TotalSeconds
  '{0,-15} {1,8:N1} KB/s written to C: over {2:N0} s' -f $run, (((DiskBytes) - $b) / 1KB / $s), $s
}
