param(
    [Parameter(Mandatory, ParameterSetName="Dxgi")][Guid] $CodeViewGuid,
    [Parameter(Mandatory, ParameterSetName="Dxgi")][uint32] $Age,
    [Parameter(Mandatory, ParameterSetName="Dxgi")][ValidatePattern('^(0x)?[0-9A-Fa-f]{1,8}$')][string] $GetterRva,
    [Parameter(Mandatory, ParameterSetName="AudioSes")][ValidatePattern('^48484131[0-9A-Fa-f]{136}\z')][string] $AudioSesPayload,
    [Parameter(Mandatory)][string] $OutputDirectory
)

$ErrorActionPreference = 'Stop'
if ($PSCmdlet.ParameterSetName -eq 'AudioSes') {
    $bytes = [Convert]::FromHexString($AudioSesPayload)
    $CodeViewGuid = [Guid]::new([byte[]]$bytes[16..31])
    $Age = [BitConverter]::ToUInt32($bytes, 32)
    $kind = 'AudioSes'
} else {
    $kind = 'Dxgi'
    $rva = [Convert]::ToUInt32(($GetterRva -replace '^0x', ''), 16)
    if ($CodeViewGuid -eq [Guid]::Empty -or $Age -eq 0 -or $rva -eq 0) {
        throw 'The CodeView GUID, age, and getter RVA must be nonzero.'
    }
    $bytes = [Text.Encoding]::ASCII.GetBytes('HHQ1RSDS') + $CodeViewGuid.ToByteArray() +
        [BitConverter]::GetBytes($Age) + [BitConverter]::GetBytes($rva)
}
$directory = New-Item -ItemType Directory -Force -Path $OutputDirectory
$name = 'HydraHook{0}-{1}-{2}.dll' -f $kind, $CodeViewGuid.ToString('N'), $Age
$source = Join-Path $directory.FullName 'catalog.c'
$object = Join-Path $directory.FullName 'catalog.obj'
$dll = Join-Path $directory.FullName $name
$data = ($bytes | ForEach-Object { '0x{0:x2}' -f $_ }) -join ', '
@"
#pragma section(".hhcat", read)
__declspec(allocate(".hhcat")) const unsigned char HydraHookCatalog[] = { $data };
"@ | Set-Content -LiteralPath $source -Encoding utf8NoBOM

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$compiler = & $vswhere -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Tools\MSVC\*\bin\Hostx64\x64\cl.exe' | Select-Object -First 1
if (-not $compiler) { throw 'MSVC x64 compiler not found.' }
$linker = Join-Path (Split-Path -Parent $compiler) 'link.exe'
& $compiler /nologo /c /TC /GS- /Zl "/Fo$object" $source | Out-Host
if ($LASTEXITCODE -ne 0) { throw "Catalog compilation failed ($LASTEXITCODE)." }
& $linker /NOLOGO /DLL /NOENTRY /NODEFAULTLIB /MACHINE:X64 /INCLUDE:HydraHookCatalog "/OUT:$dll" $object | Out-Host
if ($LASTEXITCODE -ne 0) { throw "Catalog link failed ($LASTEXITCODE)." }
Get-Item -LiteralPath $dll
