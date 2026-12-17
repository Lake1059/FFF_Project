# Builds the IAMF element-tap runtime test without linking the full FFF.Native DLL.
# IamfAudioDecoder is compiled directly so the test exercises the same source as
# the product without exporting private C++ symbols.

$ErrorActionPreference = 'Stop'
$kernel = Split-Path $PSScriptRoot -Parent
$tests = $PSScriptRoot
$out = Join-Path $kernel ('.tmp-tests\iamf-element-tap-' + [guid]::NewGuid().ToString('N'))
$libiamf = Join-Path $kernel '.deps\native\libiamf'
$ffmpeg = Join-Path $kernel '.deps\native\ffmpeg'
$libs = Join-Path $libiamf 'lib\x64'
$build = Join-Path $out 'build'
New-Item -ItemType Directory -Path $build | Out-Null

$response = Join-Path $build 'IamfElementTapTests.libs.rsp'
$entries = @(
    (Join-Path $libs 'iamf.lib'),
    (Join-Path $libs 'oar.lib'),
    (Join-Path $libs 'obr_capi.lib'),
    (Join-Path $libs 'obr.lib'),
    (Join-Path $libs 'pffft.lib'),
    (Join-Path $libs 'FLAC.lib'),
    (Join-Path $libs 'opus.lib'),
    (Join-Path $libs 'fdk-aac.lib'),
    (Join-Path $ffmpeg 'lib\x64\avutil-61.lib'),
    (Join-Path $ffmpeg 'lib\x64\swresample-7.lib')
)
$entries += Get-ChildItem -LiteralPath (Join-Path $libs 'absl') -Filter '*.lib' |
    ForEach-Object { $_.FullName }
$entries += @('ole32.lib', 'user32.lib', 'shell32.lib', 'advapi32.lib')
$libArgs = ($entries | ForEach-Object { '"' + $_ + '"' }) -join ' '
Set-Content -LiteralPath $response -Value $entries -Encoding ascii

$bat = Join-Path $build 'IamfElementTapTests.build.bat'
$lines = @(
    '@echo off',
    'set "PATH=C:\Windows\System32;C:\Windows;C:\Windows\System32\Wbem"',
    'call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul',
    ('cl /nologo /std:c++20 /EHsc /MD /Od /Zi /W4 /WX- /utf-8 /DFFF_WITH_LIBIAMF=1 ' +
        '/I"' + $kernel + '\FFF.Native" ' +
        '/I"' + $libiamf + '\include" ' +
        '/I"' + $libiamf + '\oar\include" ' +
        '/I"' + $ffmpeg + '\include" ' +
        '"' + $kernel + '\FFF.Native\3FP\Audio\IamfAudioDecoder.cpp" ' +
        '"' + $kernel + '\FFF.Native\3FP\Audio\SpatialAudioBridge.cpp" ' +
        '"' + $kernel + '\FFF.Native\3FP\Spatial\SpatialEngine.cpp" ' +
        '"' + $kernel + '\FFF.Native\3FP\Spatial\SpatialTypes.cpp" ' +
        '"' + $kernel + '\FFF.Native\3FP\Spatial\LoudnessMeter.cpp" ' +
        '"' + $tests + '\IamfElementTapTests.cpp" ' +
        '/Fe:"' + $out + '\IamfElementTapTests.exe" ' +
        '/link /DEBUG /LIBPATH:"' + $libs + '" ' + $libArgs)
)
Set-Content -LiteralPath $bat -Value $lines -Encoding ascii
& $bat
exit $LASTEXITCODE
