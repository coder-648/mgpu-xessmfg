@echo off
rem Build all fr_codec CSO variants (normal / packed / depth-fp16 / tile-delta) from fr_codec.hlsl
setlocal
call "%~dp0..\env_setup.bat" >nul 2>&1
set "HLSL=%~dp0fr_codec.hlsl"
set "OUT=%~dp0..\bin\shaders"
fxc /nologo /T cs_5_0 /E Encode /DFR_MV_V3=1 /Fo "%OUT%\fr_encode.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DFR_MV_V3=1 /Fo "%OUT%\fr_decode.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DDEPTH32=1 /Fo "%OUT%\fr_encode32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DDEPTH32=1 /DFR_DEPTH_V3=1 /Fo "%OUT%\fr_decode32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E EncodePacked /DPACKED_WIRE=1 /Fo "%OUT%\fr_encodep.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E DecodePacked /DPACKED_WIRE=1 /Fo "%OUT%\fr_decodep.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E EncodePacked /DDEPTH32=1 /DPACKED_WIRE=1 /Fo "%OUT%\fr_encodep32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E DecodePacked /DDEPTH32=1 /DPACKED_WIRE=1 /Fo "%OUT%\fr_decodep32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DDEPTH32=1 /DDEPTH_FP16=1 /DFR_DEPTH_V3=1 /Fo "%OUT%\fr_encode32f16.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E EncodePacked /DDEPTH32=1 /DDEPTH_FP16=1 /DPACKED_WIRE=1 /Fo "%OUT%\fr_encodep32f16.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DTILE_DELTA=1 /Fo "%OUT%\fr_encd.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DTILE_DELTA=1 /Fo "%OUT%\fr_decd.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DDEPTH32=1 /DTILE_DELTA=1 /Fo "%OUT%\fr_encd32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DDEPTH32=1 /DTILE_DELTA=1 /Fo "%OUT%\fr_decd32.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DDEPTH32=1 /DDEPTH_FP16=1 /DTILE_DELTA=1 /Fo "%OUT%\fr_encd32f16.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DUIFMT_R10=1 /DUI_ALPHA_SPARSE=1 /Fo "%OUT%\fr_encode10.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Encode /DUIFMT_R10=1 /DFR_COLOUR_V3=1 /Fo "%OUT%\fr_encode10o.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DUIFMT_R10=1 /DFR_COLOUR_V3=1 /Fo "%OUT%\fr_decode10.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DUIFMT_R10=1 /DFR_COLOUR_V3=1 /DFINAL_COMPOSE=1 /Fo "%OUT%\fr_decode10_final.cso" "%HLSL%" || exit /b 1
rem ★ 2026-12-25（packed colour wire, MGPU_COLOUR_PACKED=1）：颜色 v3 + PACKED_WIRE
fxc /nologo /T cs_5_0 /E EncodePacked /DUIFMT_R10=1 /DFR_COLOUR_V3=1 /DPACKED_WIRE=1 /Fo "%OUT%\fr_encode10op.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E DecodePacked /DUIFMT_R10=1 /DFR_COLOUR_V3=1 /DPACKED_WIRE=1 /Fo "%OUT%\fr_decode10p.cso" "%HLSL%" || exit /b 1
rem ★ 2026-12-28（UI 原图 RGBA8，uiMode=2）：游戏 UI tag（UIColorAndAlpha，R8G8B8A8_UNORM_SRGB）
fxc /nologo /T cs_5_0 /E Encode /DUIFMT_RGBA8=1 /Fo "%OUT%\fr_encode8.cso" "%HLSL%" || exit /b 1
fxc /nologo /T cs_5_0 /E Decode /DUIFMT_RGBA8=1 /Fo "%OUT%\fr_decode8.cso" "%HLSL%" || exit /b 1
echo [cso] all fr_codec CSOs built
exit /b 0
