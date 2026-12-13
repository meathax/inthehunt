# Run from the repository root. tar creates fixtures only. The importer cannot launch it.
$ErrorActionPreference = 'Stop'
$compiler = '.local/zig-x86_64-windows-0.16.0/zig.exe'
$sources = (Get-ChildItem src/third_party/lzma-sdk/*.c).FullName
& $compiler cc -target x86_64-windows-gnu -std=c99 -DZ7_NO_METHODS_FILTERS -Wall -Wextra -municode tools/test_world_import.c src/third_party/puff/puff.c @sources -lbcrypt -o .local/import-test.exe
if ($LASTEXITCODE) { throw 'Importer test compilation failed' }

$work = New-Item -ItemType Directory (Join-Path .local ('import-test-' + [guid]::NewGuid()))
Push-Location $work.FullName
try {
    foreach ($letter in 'a','b','c') {
        [IO.File]::WriteAllText("$PWD/$letter", ($letter.ToUpperInvariant() * 32768))
    }
    function Test-RomArchive($name, $expected) {
        & ../import-test.exe "$PWD/$name" "$PWD/$name-cache"
        if ($LASTEXITCODE -ne $expected) { throw "Unexpected result $LASTEXITCODE for $name" }
        Write-Host "PASS $name"
    }
    Compress-Archive a,b 'full set.zip'
    Compress-Archive a,b stored.zip -CompressionLevel NoCompression
    Compress-Archive a split.zip
    Compress-Archive a,c wrong.zip
    Set-Content broken.zip 'bad archive'
    tar.exe -cf both.7z --format 7zip a b
    if ($LASTEXITCODE) { throw 'Cannot create 7z fixture' }
    Test-RomArchive 'full set.zip' 0
    Test-RomArchive stored.zip 0
    Test-RomArchive both.7z 0
    Test-RomArchive wrong.zip 1
    Test-RomArchive broken.zip 1
    tar.exe -cf inthunt.7z --format 7zip b
    if ($LASTEXITCODE) { throw 'Cannot create parent fixture' }
    Test-RomArchive split.zip 0
} finally {
    Pop-Location
}
