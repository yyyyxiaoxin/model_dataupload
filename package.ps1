param([string]$Out)
$ErrorActionPreference='Stop'
$env:PYTHONUTF8='1'
$env:PYTHONDONTWRITEBYTECODE='1'
if($env:IDF_PYTHON_ENV_PATH){
    $glovePython=Join-Path $env:IDF_PYTHON_ENV_PATH 'Scripts\python.exe'
}elseif(Test-Path 'D:\Espressif\tools\python\v6.1\venv\Scripts\python.exe'){
    $glovePython='D:\Espressif\tools\python\v6.1\venv\Scripts\python.exe'
}else{$glovePython=(Get-Command python -ErrorAction Stop).Source}
$arguments=@((Join-Path $PSScriptRoot 'package.py'))
if($Out){$arguments+=@('--out',$Out)}
& $glovePython @arguments
exit $LASTEXITCODE
