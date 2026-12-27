# Builds the player's program: one small .exe that runs on every Windows 10 and 11 without anything installed.
param([Parameter(Mandatory)][string]$Data, [Parameter(Mandatory)][string]$Out)
$P = Split-Path (Split-Path $PSScriptRoot); $fw = "$env:WINDIR\Microsoft.NET\Framework64\v4.0.30319"
$refs = 'mscorlib','System','System.Core','System.Drawing','System.Windows.Forms','System.IO.Compression' | % { "/r:$fw\$_.dll" }
& "$P\toolchain\dotnet\dotnet.exe" "$P\toolchain\dotnet\sdk\8.0.427\Roslyn\bincore\csc.dll" /nologo /noconfig /nostdlib /target:winexe /platform:x64 /optimize+ /langversion:7.3 /utf8output `
  $refs "/win32icon:$P\launcher\refrightened.ico" "/resource:$Data,data.zip" "/resource:$PSScriptRoot\texts.txt,texts.txt" "/out:$Out" (Get-ChildItem $PSScriptRoot -Filter *.cs | % FullName)
if ($LASTEXITCODE) { exit 1 }; "$Out $((Get-Item $Out).Length) bytes"
