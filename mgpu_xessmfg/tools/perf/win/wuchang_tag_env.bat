@echo off
rem ============================================================
rem  wuchang_tag_env.bat -- shared tag -> DMA env for Wuchang (same mapping
rem  as the 2077 run_2077_auto_*.bat / run_2077_mvdppdma.bat).
rem  called by prod_wuchang_inst.bat / cons_wuchang_inst.bat / launchers so the
rem  producer (ini) and consumer (env) always agree. External env wins.
rem  usage: call wuchang_tag_env.bat <tag>
rem ============================================================
set "TAG=%~1"
if /I "%TAG%"=="auto_nd" goto t_nd
if /I "%TAG%"=="auto_cd" goto t_cd
if /I "%TAG%"=="auto_cdma" goto t_cdma
rem auto family + fixed-k tags (k2/k3/fr/m3/auto): V29 final = DMA full on
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=1"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=0"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=1"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=1"
exit /b 0
:t_nd
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=0"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=0"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=0"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=0"
exit /b 0
:t_cd
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=0"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=1"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=0"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=0"
exit /b 0
:t_cdma
if not defined MGPU_COLOUR_DMA set "MGPU_COLOUR_DMA=1"
if not defined MGPU_COLOUR_DIRECT set "MGPU_COLOUR_DIRECT=0"
if not defined MGPU_COLOUR_PACKED set "MGPU_COLOUR_PACKED=1"
if not defined MGPU_MVDP_DMA set "MGPU_MVDP_DMA=0"
exit /b 0
