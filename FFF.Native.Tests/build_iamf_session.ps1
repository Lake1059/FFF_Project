$ErrorActionPreference = 'Stop'
$kernel = 'C:\PLAN\3FCompare\3fp\kernel'
$tests = Join-Path $kernel 'FFF.Native.Tests'
$out = Join-Path $tests '_out'
$build = Join-Path $out 'build'
New-Item -ItemType Directory -Force -Path $build | Out-Null

$bat = Join-Path $build 'IamfPlayerSessionTests.build.bat'
$lines = @(
    '@echo off',
    'set "PATH=C:\Windows\System32;C:\Windows;C:\Windows\System32\Wbem"',
    'call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul',
    ('cl /nologo /std:c++20 /EHsc /MD /Od /Zi /W4 /WX- /utf-8 ' +
        '/I"' + $kernel + '\FFF.Native" ' +
        '"' + $tests + '\IamfPlayerSessionTests.cpp" ' +
        '/Fe:"' + $out + '\IamfPlayerSessionTests.exe" ' +
        '/link /DEBUG "' + $kernel + '\FFF.Native\x64\Release\FFF.Native.lib" ole32.lib')
)
Set-Content -LiteralPath $bat -Value $lines -Encoding ascii
& $bat
exit $LASTEXITCODE
