@echo off
rem Compiles src\vulkan_nr_range.hlsl to SPIR-V and regenerates src\vulkan_nr_range_shader.hpp.
rem Needs a SPIR-V-capable dxc (the Windows SDK copy is built without it): unpack the DirectXShaderCompiler
rem release zip into build\dxc-spirv (bin\x64\dxc.exe).
setlocal
for %%I in ("%~dp0..\..") do set "ROOT=%%~fI\"
set "DXC=%ROOT%build\dxc-spirv\bin\x64\dxc.exe"
if not exist "%DXC%" ( echo Missing SPIR-V dxc: %DXC% & exit /b 1 )
"%DXC%" -nologo -spirv -fspv-target-env=vulkan1.0 -T cs_6_2 -E main -HV 2021 -Fo "%ROOT%build\vulkan_nr_range.spv" "%ROOT%src\vulkan_nr_range.hlsl" || exit /b 1
python "%ROOT%tools\spirv_to_header.py" "%ROOT%build\vulkan_nr_range.spv" "%ROOT%src\vulkan_nr_range_shader.hpp" g_vulkan_nr_range_shader || exit /b 1
endlocal
