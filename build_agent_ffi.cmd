@echo off
call "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\Tools\VsDevCmd.bat" -arch=x64 -host_arch=x64
set "LIBCLANG_PATH=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\Llvm\x64\bin"
set "PATH=%LIBCLANG_PATH%;%PATH%"
set "CC=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\cl.exe"
set "CXX=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\cl.exe"
set "AR=C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Tools\MSVC\14.44.35207\bin\Hostx64\x64\lib.exe"
set "OPENSSL_DIR=C:\Program Files\PostgreSQL\17"
set "OPENSSL_LIB_DIR=C:\Program Files\PostgreSQL\17\lib"
set "OPENSSL_INCLUDE_DIR=C:\Program Files\PostgreSQL\17\include"
set "PROTOC=D:\Ajna\ajna-browser-core\tools\protoc\bin\protoc.exe"
set "PATH=C:\Program Files\PostgreSQL\17\bin;%PATH%"
set "PATH=%PATH:C:\msys64\mingw64\bin;=%"
set "PATH=%PATH:C:\ProgramData\mingw64\mingw64\bin;=%"
cd /d D:\Ajna\blockchain\essi-rs\src
cargo +nightly build -p agent_ffi --release --features blockchain,mesh,webrtc,browser-sync --target x86_64-pc-windows-msvc
