@echo off
setlocal
for %%I in ("%~dp0..\..") do set "ROOT=%%~fI\"
call "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
call "%ROOT%scripts\build\build-vulkan-range-shader.cmd" || exit /b 1
cl /nologo /W4 /WX /EHsc /O2 /MT /std:c++20 /I"%ROOT%build\vulkan-headers-api\Include" /Fe:"%ROOT%build\vulkan_nr_range.exe" /Fo:"%ROOT%build\vulkan_nr_range.obj" "%ROOT%tests\vulkan_nr_range.cpp" || exit /b 1
"%ROOT%build\vulkan_nr_range.exe" || exit /b 1
endlocal
