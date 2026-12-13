$ErrorActionPreference = 'Stop'

$toolsDir = Split-Path -Parent $MyInvocation.MyCommand.Definition

$packageArgs = @{
  packageName    = $env:ChocolateyPackageName
  unzipLocation  = $toolsDir
  url64bit       = 'https://github.com/e313373/FastScanner/releases/download/v1.0.0/FastScanner-v1.0.0-win-x64.zip'
  checksum64     = '415135d5f3b6fc5f7486849dc5212f32327f029b217d6ea0c1133f334f6e8790'
  checksumType64 = 'sha256'
}
Install-ChocolateyZipPackage @packageArgs

# Chocolatey puts a shim on the PATH for every .exe under the package folder:
# fsscan.exe (console) and FastScanner.exe. Mark FastScanner.exe as a GUI app so
# its shim does not wait for the window to close.
New-Item -ItemType File -Force -Path (Join-Path $toolsDir 'FastScanner\FastScanner.exe.gui') | Out-Null
