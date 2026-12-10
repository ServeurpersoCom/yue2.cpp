@echo off

set PATH=%~dp0.venv-vocal\Scripts;%~dp0build\Release;%PATH%

rem Multi-GPU: set GGML_BACKEND to pick a device (CUDA0, CUDA1, Vulkan0...)
rem set GGML_BACKEND=CUDA0
rem set GGML_BACKEND=Vulkan0

rem FTW Q6_K for the 8 GB laptop GPU. Bound the KV cache for VRAM headroom.
build\Release-studio-ports\yue-server.exe ^
    --host 127.0.0.1 ^
    --port 8087 ^
    --model models\YuE2-RS-FTW-4.6B-Q6_K.gguf ^
    --max-seq 12288 ^
    --vae models\YuE2-Vae-F32.gguf ^
    --transcriber models\SheetSage2-Q8_0.gguf

pause
