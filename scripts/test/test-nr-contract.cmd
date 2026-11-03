@echo off
rem Builds the isolated D3D12 NR contract probe and runs it beside a copy of the
rem given nvngx_dlssnr.dll. Usage: test-nr-contract.cmd <dll> <label> [probe args]
setlocal
for %%I in ("%~dp0..\..") do set "ROOT=%%~fI\"
if "%~2"=="" (echo usage: test-nr-contract.cmd ^<nvngx_dlssnr.dll^> ^<label^> [args] & exit /b 1)
set "OUT=%ROOT%build\nr-contract\%~2"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
if not exist "%OUT%\nvngx_dlssnr.dll" copy /y "%~1" "%OUT%\nvngx_dlssnr.dll" >nul || exit /b 1
if not exist "%ROOT%build\nr_contract_probe.exe" (
  call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
  cl /nologo /W4 /WX /EHsc /O2 /MT /std:c++20 /I"%ROOT%build\dlss-sdk-api\include" /Fe:"%ROOT%build\nr_contract_probe.exe" /Fo:"%ROOT%build\nr_contract_probe.obj" "%ROOT%tests\nr_contract_probe.cpp" /link d3d12.lib dxgi.lib version.lib advapi32.lib user32.lib shlwapi.lib "%ROOT%build\dlss-sdk-api\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib" || exit /b 1
)
copy /y "%ROOT%build\nr_contract_probe.exe" "%OUT%\nr_contract_probe.exe" >nul || exit /b 1
shift & shift
set ARGS=
:collect
if "%~1"=="" goto run
set ARGS=%ARGS% %1
shift
goto collect
:run
"%OUT%\nr_contract_probe.exe"%ARGS%
