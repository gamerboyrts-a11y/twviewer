$ErrorActionPreference = 'Stop'

$project = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$ciaRoot = $PSScriptRoot
$tools = Join-Path $ciaRoot 'tools'
$meta = Join-Path $ciaRoot 'meta'
$bannerImagePath = Join-Path $meta 'banner.png'
$name = 'twviewer-1.0.8'
$shortTitle = 'TwViewer 1.0.8'
$uniqueId = '0xECA11'
$product = 'CTR-TWVR'
$work = Join-Path $ciaRoot "work\$name"
$output = Join-Path $project "$name.cia"
$titleVersion = 1032  # 1.0.8

$devkitProRoot = 'C:\devkitPro'
$gcc = Join-Path $devkitProRoot 'devkitARM\bin\arm-none-eabi-gcc.exe'
$libctru = Join-Path $devkitProRoot 'libctru'
$portlibs = Join-Path $devkitProRoot 'portlibs\3ds'

function Find-Tool([string]$name) {
    $local = Join-Path $tools $name
    if (Test-Path -LiteralPath $local) { return $local }
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

$makerom = Find-Tool 'makerom.exe'
$bannertool = Find-Tool 'bannertool.exe'
$missing = @()
if (-not (Test-Path -LiteralPath $gcc)) { $missing += 'devkitARM arm-none-eabi-gcc.exe' }
if (-not $makerom) { $missing += 'makerom.exe' }
if (-not $bannertool) { $missing += 'bannertool.exe' }
if ($missing.Count) {
    throw "Missing tools: $($missing -join ', '). CIA packagers belong in $tools."
}

Add-Type -AssemblyName System.Drawing
$bannerImage = [System.Drawing.Image]::FromFile($bannerImagePath)
try {
    if ($bannerImage.Width -ne 256 -or $bannerImage.Height -ne 128) {
        throw "CIA banner must be 256x128 pixels; found $($bannerImage.Width)x$($bannerImage.Height)."
    }
} finally {
    $bannerImage.Dispose()
}

New-Item -ItemType Directory -Force -Path $work | Out-Null
$flags = @(
    '-Wall', '-O2', '-fomit-frame-pointer', '-ffunction-sections',
    '-march=armv6k', '-mtune=mpcore', '-mfloat-abi=hard', '-mtp=soft',
    '-D__3DS__', '-DNEW3DS',
    ('-I' + (Join-Path $project 'include')),
    ('-I' + (Join-Path $project 'library\include')),
    ('-I' + (Join-Path $libctru 'include')),
    ('-I' + (Join-Path $portlibs 'include'))
)

$units = @('main', 'audio', 'video', 'chat', 'compat', 'mvd_session')
$flags += '-DTWVIEWER_MVD_SESSION'
foreach ($unit in $units) {
    & $gcc @flags '-c' (Join-Path $project "source\$unit.c") '-o' (Join-Path $work "$unit.o")
    if ($LASTEXITCODE -ne 0) { throw "Compilation failed for $unit.c ($LASTEXITCODE)" }
}

$elf = Join-Path $work 'twviewer.elf'
$linkArgs = @(
    '-specs=3dsx.specs', '-march=armv6k', '-mtune=mpcore', '-mfloat-abi=hard', '-mtp=soft',
    ('-Wl,-Map,' + (Join-Path $work 'twviewer.map'))
) + @(foreach ($unit in $units) { Join-Path $work "$unit.o" }) + @(
    ('-L' + (Join-Path $project 'library\lib')),
    ('-L' + (Join-Path $libctru 'lib')),
    ('-L' + (Join-Path $portlibs 'lib')),
    '-lcitro2d', '-lcitro3d', '-lavcodec', '-lavutil', '-lswresample', '-lx264', '-lmp3lame', '-ldav1d',
    '-lcurl', '-lmbedtls', '-lmbedx509', '-lmbedcrypto', '-lz', '-lctru', '-lm',
    '-o', $elf
)
$linkArgs += '-Wl,--wrap=__libctru_exit'
& $gcc @linkArgs
if ($LASTEXITCODE -ne 0) { throw "ELF link failed ($LASTEXITCODE)" }

$banner = Join-Path $work 'banner.bnr'
$icon = Join-Path $work 'icon.icn'
$iconImagePath = Join-Path $meta 'icon.png'
& $bannertool makebanner -i $bannerImagePath -a (Join-Path $meta 'banner.wav') -o $banner
if ($LASTEXITCODE -ne 0) { throw "bannertool makebanner failed ($LASTEXITCODE)" }
& $bannertool makesmdh -s $shortTitle -l "$shortTitle for New 3DS" -p 'TwViewer' -i $iconImagePath -o $icon
if ($LASTEXITCODE -ne 0) { throw "bannertool makesmdh failed ($LASTEXITCODE)" }

Push-Location $project
try {
    & $makerom -f cia -o $output -target t -exefslogo `
        -elf $elf -rsf (Join-Path $ciaRoot 'app.rsf') -banner $banner -icon $icon `
        '-DAPP_TITLE=TwViewer' "-DAPP_PRODUCT_CODE=$product" "-DAPP_UNIQUE_ID=$uniqueId" `
        '-DAPP_ROMFS=romfs' '-DAPP_VERSION_MAJOR=1' -ver $titleVersion
    if ($LASTEXITCODE -ne 0) { throw "makerom failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}

$tool3dsx = Join-Path $devkitProRoot 'tools\bin\3dsxtool.exe'
$homebrew = Join-Path $project "$name.3dsx"
& $tool3dsx $elf $homebrew "--smdh=$icon" ("--romfs=" + (Join-Path $project 'romfs'))
if ($LASTEXITCODE -ne 0) { throw "3dsxtool failed ($LASTEXITCODE)" }
Write-Output "Built $homebrew"

$result = Get-Item -LiteralPath $output
Write-Output "Built $($result.FullName) ($($result.Length) bytes)"
