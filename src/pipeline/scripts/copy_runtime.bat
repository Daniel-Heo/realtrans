@echo off
REM copy_runtime.bat - copy engine runtime files into the exe folder (replaces copy_runtime.py, no Python needed)
REM usage: copy_runtime.bat <out-dir> [--cuda-dir <dir>] [--no-cuda]
REM CUDA DLL folder: --cuda-dir, else env RT_CUDA_DLL_DIR, else dev default C:\python\Lib\site-packages\torch\lib
REM Files with the same size and time are skipped (robocopy default).
REM ASCII only, no BOM (cmd.exe misreads a BOM on the first line).
setlocal EnableDelayedExpansion
if "%~1"=="" (
    echo usage: copy_runtime.bat ^<out-dir^> [--cuda-dir dir] [--no-cuda]
    exit /b 2
)
for %%I in ("%~1") do set "OUT=%%~fI"
for %%I in ("%~dp0..\..") do set "SRC=%%~fI"
set "CUDA_DIR="
set "NO_CUDA="
shift
:args
if "%~1"=="" goto args_done
if /i "%~1"=="--cuda-dir" (
    set "CUDA_DIR=%~2"
    shift
) else if /i "%~1"=="--no-cuda" (
    set "NO_CUDA=1"
)
shift
goto args
:args_done
if not defined CUDA_DIR if defined RT_CUDA_DLL_DIR set "CUDA_DIR=%RT_CUDA_DLL_DIR%"
if not defined CUDA_DIR if exist "C:\python\Lib\site-packages\torch\lib" set "CUDA_DIR=C:\python\Lib\site-packages\torch\lib"
if not exist "%OUT%" mkdir "%OUT%"

set /a MISSING=0
set /a FAILED=0
call :copyset "%SRC%\third_party\onnxruntime\lib" onnxruntime.dll onnxruntime_providers_shared.dll onnxruntime_providers_cuda.dll
call :copyset "%SRC%\third_party\onnxruntime_genai\lib" onnxruntime-genai.dll onnxruntime-genai-cuda.dll
call :copyset "%SRC%\download" model_sources.json
call :copyset "%SRC%\filter" hallucination_filter_cohere.json
call :copyset "%SRC%" lmenu_normal.png lmenu_over.png progressbar.png progressbar_silver.png
if defined NO_CUDA goto done
if not defined CUDA_DIR (
    echo [copy] warning: no CUDA DLL folder ^(--cuda-dir or RT_CUDA_DLL_DIR^) - CPU only
    goto done
)
call :copyset "%CUDA_DIR%" cudart64_13.dll cublas64_13.dll cublasLt64_13.dll cufft64_12.dll cudnn64_9.dll cudnn_adv64_9.dll cudnn_cnn64_9.dll cudnn_engines_precompiled64_9.dll cudnn_engines_runtime_compiled64_9.dll cudnn_engines_tensor_ir64_9.dll cudnn_ext64_9.dll cudnn_graph64_9.dll cudnn_heuristic64_9.dll cudnn_ops64_9.dll nvrtc64_130_0.dll nvrtc-builtins64_130.dll nvJitLink_130_0.dll
:done
echo [copy] %OUT%: missing %MISSING%, failed %FAILED%
if %FAILED% gtr 0 exit /b 1
exit /b 0

REM :copyset <src-dir> <file>... - robocopy skips same size/time; exit code 8+ is a failure
:copyset
set "DIR=%~1"
shift
set "FILES="
:copyset_loop
if "%~1"=="" goto copyset_run
if exist "%DIR%\%~1" (
    set "FILES=!FILES! "%~1""
) else (
    echo [copy] warning: source missing %DIR%\%~1
    set /a MISSING+=1
)
shift
goto copyset_loop
:copyset_run
if not defined FILES exit /b 0
robocopy "%DIR%" "%OUT%" !FILES! /NJH /NJS /NP /NDL /NFL /NC /NS /R:1 /W:1 >nul
if errorlevel 8 (
    echo [copy] error: robocopy failed in %DIR%
    set /a FAILED+=1
)
exit /b 0
