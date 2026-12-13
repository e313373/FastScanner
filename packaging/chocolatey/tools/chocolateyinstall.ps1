$ErrorActionPreference = 'Stop'

$toolsDir = Split-Path -Parent $MyInvocation.MyCommand.Definition

$packageArgs = @{
  packageName    = $env:ChocolateyPackageName
  unzipLocation  = $toolsDir
  url64bit       = 'https://github.com/e313373/FastScanner/releases/download/v1.1.0/FastScanner-v1.1.0-win-x64.zip'
  checksum64     = 'b482892a04a8b260da55340df40557521b457035f76238369dc38163fd5f54b2'
  checksumType64 = 'sha256'
}
Install-ChocolateyZipPackage @packageArgs

# Chocolatey puts a shim on the PATH for every .exe under the package folder:
# fsscan.exe (console) and FastScanner.exe. Mark FastScanner.exe as a GUI app so
# its shim does not wait for the window to close.
New-Item -ItemType File -Force -Path (Join-Path $toolsDir 'FastScanner\FastScanner.exe.gui') | Out-Null
