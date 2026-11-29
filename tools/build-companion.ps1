$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\toolchain.ps1"

$root = Split-Path $PSScriptRoot
$source = Join-Path $root 'companion'
$out = Join-Path $root 'out\companion'
$obj = Join-Path $root 'out\obj\companion'
New-Item -ItemType Directory -Force $out, $obj | Out-Null

$common = @('/nologo', '/std:c++20', '/EHsc', '/O2', '/MT', '/W4', '/WX', '/external:anglebrackets', '/external:W0', '/Zi',
    "/external:I$root\third_party\nvenc", '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/DWIN32_LEAN_AND_MEAN', '/D_CRT_SECURE_NO_WARNINGS')

$sources = Get-ChildItem $source -Filter *.cpp
# /FS because the parallel compilers of /MP share one program database.
$compile = $common + @('/c', '/MP', '/FS', "/Fo$obj\", "/Fd$obj\vc.pdb")
$compile += $sources | Select-Object -ExpandProperty FullName
& cl.exe @compile
if ($LASTEXITCODE -ne 0) { throw 'companion compile failed' }

$libraries = 'd3d11.lib', 'dxgi.lib', 'mfplat.lib', 'mfuuid.lib', 'ole32.lib', 'oleaut32.lib', 'ws2_32.lib', 'user32.lib', 'advapi32.lib', 'avrt.lib', 'shcore.lib', 'setupapi.lib',
    'bcrypt.lib', 'shell32.lib', 'gdi32.lib', 'iphlpapi.lib'
# One set of objects, linked once per program: the console companion, and the tray program that only listens.
$programs = @{ name = 'aum-companion'; entry = 'main'; subsystem = 'CONSOLE' }, @{ name = 'aum-agent'; entry = 'agent_main'; subsystem = 'WINDOWS' }
# From the sources rather than from the folder, so that the object of a file that was deleted is not linked.
$shared = $sources | Where-Object { $programs.entry -notcontains $_.BaseName } | ForEach-Object { Join-Path $obj "$($_.BaseName).obj" }
foreach ($program in $programs) {
    $link = @('/nologo', "/SUBSYSTEM:$($program.subsystem)", "/OUT:$out\$($program.name).exe", "/PDB:$obj\$($program.name).pdb", '/DEBUG', '/OPT:REF', '/OPT:ICF', '/INCREMENTAL:NO')
    & link.exe @($link + $libraries + $shared + (Join-Path $obj "$($program.entry).obj"))
    if ($LASTEXITCODE -ne 0) { throw "$($program.name) link failed" }
}

# Every test is linked against the programs' own objects, so it tests the code that ships and needs no list of what it uses.
$testObj = Join-Path $root 'out\obj\tests'
New-Item -ItemType Directory -Force $testObj | Out-Null
foreach ($test in Get-ChildItem "$source\tests" -Filter *_test.cpp) {
    $testCompile = $common + @("/Fo$testObj\", "/Fd$testObj\vc.pdb", "/Fe:$out\$($test.BaseName).exe", $test.FullName) + $shared + $libraries
    & cl.exe @testCompile
    if ($LASTEXITCODE -ne 0) { throw "$($test.BaseName) compile failed" }
    & "$out\$($test.BaseName).exe"
    if ($LASTEXITCODE -ne 0) { throw "$($test.BaseName) failed" }
}

Write-Host "companion ready: $out\aum-companion.exe and $out\aum-agent.exe"
