# SPDX-License-Identifier: MIT
# The redistributed DLL must run on any x86-64 PC (no AVX-512 code outside the CRT's runtime dispatch) and carry
# its version: version.json next to it and a VERSIONINFO resource (Explorer > Properties > Details).
# Used by ci.yml and release.yml. Usage: pwsh tools/check_windows_dll.ps1 [build dir, default build/host]
param([string]$Build = "build/host")
$ErrorActionPreference = "Stop"
$dll = "$Build/Release/fefw_runtime_patcher.dll"
if (-not (Test-Path $dll)) { throw "missing $dll" }
if (-not (Test-Path "$Build/Release/version.json")) { throw "missing version.json next to the DLL" }
$vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath
$dumpbin = Get-ChildItem "$vs\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" | Select-Object -Last 1
$zmm = (& $dumpbin.FullName /nologo /disasm $dll | Select-String -SimpleMatch "zmm").Count
Write-Host "zmm instructions (dll): $zmm"
if ($zmm -gt 0) { throw "AVX-512 code in the DLL (see README: PC recompilation runtimes)" }
$patcher = "$Build/Release/fefw_npdm_patcher.exe"
if (-not (Test-Path $patcher)) { throw "missing $patcher" }
$zmm_p = (& $dumpbin.FullName /nologo /disasm $patcher | Select-String -SimpleMatch "zmm").Count
Write-Host "zmm instructions (fefw_npdm_patcher.exe): $zmm_p"
if ($zmm_p -gt 0) { throw "AVX-512 code in fefw_npdm_patcher.exe" }
$want = (Get-Content "$Build/version.json" | ConvertFrom-Json).version
$have = (Get-Item $dll).VersionInfo.ProductVersion
Write-Host "VERSIONINFO: $have"
if ($have -ne $want) { throw "DLL ProductVersion '$have' != version.json '$want'" }
