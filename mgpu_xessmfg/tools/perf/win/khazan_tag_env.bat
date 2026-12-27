@echo off
rem ============================================================
rem  khazan_tag_env.bat -- shared tag -> DMA env for Khazan (same mapping
rem  as pbz_tag_env.bat / run_2077_auto_*.bat / run_2077_mvdppdma.bat).
rem  called by prod_khazan_live.bat / cons_khazan_launch.bat / launchers so
rem  the producer (ini) and consumer (env) always agree. External env wins.
rem  usage: call khazan_tag_env.bat <tag>
rem ============================================================
set "TAG=%~1"
if /I "%TAG%"=="auto_nd" goto t_nd
if /I "%TAG%"=="auto_cd" goto t_cd
if /I "%TAG%"=="auto_cdma" goto t_cdma
rem auto family + fixed-k tags: V29 final = DMA full on (same as PBZ/2077)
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
