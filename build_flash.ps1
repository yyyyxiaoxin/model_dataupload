param(
    [ValidateSet('left','right')][string]$Hand='left',
    [string]$Port,
    [switch]$BuildOnly,
    [switch]$ValidateCapture,
    [switch]$Demo=$true,
    [string]$BuildDirectory,
    [string]$IdfPath,
    [string]$ToolsPath
)
$ErrorActionPreference='Stop'
$env:PYTHONUTF8='1'
$env:PYTHONDONTWRITEBYTECODE='1'
if(-not $env:ESP_IDF_VERSION){$env:ESP_IDF_VERSION='6.1'}
if($IdfPath){$env:IDF_PATH=$IdfPath}
if($ToolsPath){$env:IDF_TOOLS_PATH=$ToolsPath}
# Prefer the caller's initialized ESP-IDF environment on other computers.
if(-not $env:IDF_PATH){
    if(Test-Path 'D:\software\esp32\.espressif\v6.1\esp-idf\tools\idf.py'){
        $env:IDF_PATH='D:\software\esp32\.espressif\v6.1\esp-idf'
    }elseif(Test-Path 'D:\esp\v6.1\esp-idf\tools\idf.py'){
        $env:IDF_PATH='D:\esp\v6.1\esp-idf'
    }else{throw 'Run this script in an ESP-IDF 6.1 PowerShell terminal.'}
}
if(-not $env:IDF_PYTHON_ENV_PATH){
    if(-not $env:IDF_TOOLS_PATH){
        if(Test-Path 'C:\Espressif\tools\python\v6.1\venv'){$env:IDF_TOOLS_PATH='C:\Espressif\tools'}
        else{$env:IDF_TOOLS_PATH='D:\Espressif\tools'}
    }
    $env:IDF_PYTHON_ENV_PATH=Join-Path $env:IDF_TOOLS_PATH 'python\v6.1\venv'
}

if(-not (Get-Command xtensa-esp-elf-gcc -ErrorAction SilentlyContinue)){
    $gloveXtensa=Join-Path $env:IDF_TOOLS_PATH 'xtensa-esp-elf\esp-15.2.0_20251204\xtensa-esp-elf\bin'
    if(-not (Test-Path $gloveXtensa)){
        throw 'ESP-IDF compiler is not on PATH; open the ESP-IDF PowerShell terminal first.'
    }
    $fallbackPaths=@(
        $gloveXtensa,
        (Join-Path $env:IDF_TOOLS_PATH 'riscv32-esp-elf\esp-15.2.0_20251204\riscv32-esp-elf\bin'),
        (Join-Path $env:IDF_TOOLS_PATH 'esp32ulp-elf\2.38_20240113\esp32ulp-elf\bin'),
        (Join-Path $env:IDF_TOOLS_PATH 'cmake\4.0.3\bin'),
        (Join-Path $env:IDF_TOOLS_PATH 'ninja\1.12.1'),
        (Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts'),
        "$env:SystemRoot\System32"
    ) | Where-Object {Test-Path $_}
    $env:PATH=($fallbackPaths + @($env:PATH)) -join ';'
}
if(-not $env:ESP_ROM_ELF_DIR -and $env:IDF_TOOLS_PATH){
    $gloveRom=Join-Path $env:IDF_TOOLS_PATH 'esp-rom-elfs\20241011'
    if(Test-Path $gloveRom){$env:ESP_ROM_ELF_DIR=$gloveRom}
}
$glovePython=Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
$gloveIdf=Join-Path $env:IDF_PATH 'tools\idf.py'
if(-not (Test-Path $glovePython)){throw "Missing ESP-IDF Python: $glovePython"}
if(-not (Test-Path $gloveIdf)){throw "Missing ESP-IDF tools: $gloveIdf"}
if(-not (Test-Path (Join-Path $PSScriptRoot 'main\test_config.h'))){
    throw 'Copy main/test_config.example.h to main/test_config.h and fill in the server URL and access token before building.'
}
Set-Location -LiteralPath $PSScriptRoot
if(-not $Port){$Port=if($Hand -eq 'left'){'COM15'}else{'COM24'}}
if($Port -notmatch '^COM[0-9]+$'){throw 'Expected a COM port.'}
if($ValidateCapture){$Demo=$false}
if($Demo -and -not $BuildDirectory){$BuildDirectory="build_demo_$Hand"}
if(-not $BuildDirectory){
    $BuildDirectory=if($ValidateCapture){"build_validation_$Hand"}else{"build_$Hand"}
}
$gloveMode=if($ValidateCapture){'ON'}else{'OFF'}
$demoMode=if($Demo){'ON'}else{'OFF'}
$defaults='sdkconfig.defaults'
if($Demo -and $Hand -eq 'left'){$defaults+=';sdkconfig.chengdu.defaults'}
$gloveArguments=@('-D',"GLOVE_DEMO=$demoMode",'-B',$BuildDirectory,'-D','IDF_TARGET=esp32s3','-D',"GLOVE_HAND=$Hand",'-D',"GLOVE_VALIDATE_CAPTURE=$gloveMode",'-D',"SDKCONFIG=sdkconfig.$Hand",'-D',"SDKCONFIG_DEFAULTS=$defaults")
& $glovePython $gloveIdf @gloveArguments build
if($LASTEXITCODE -ne 0){exit $LASTEXITCODE}
if(-not $BuildOnly){
    & $glovePython $gloveIdf @gloveArguments -p $Port -b 460800 flash
    exit $LASTEXITCODE
}
