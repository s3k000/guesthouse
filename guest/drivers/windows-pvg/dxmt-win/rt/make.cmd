@echo off
REM SPDX-License-Identifier: MIT
REM Compiles all d3d12rt HLSL shaders to signed DXIL .cso blobs on Windows
REM using the official DirectXShaderCompiler release (dxc.exe + dxil.dll).
REM Usage: make.cmd PATH_TO_DXC_EXE OUT_DIR
setlocal enabledelayedexpansion

if "%~2"=="" (
    echo usage: make.cmd PATH_TO_DXC_EXE OUT_DIR
    exit /b 2
)
set "DXC=%~1"
set "OUT=%~2"
set "HERE=%~dp0"
if not exist "%OUT%" mkdir "%OUT%"

"%DXC%" -T cs_6_5 -E cs_rq_root  -Fo "%OUT%\rt_cs_rq_root.cso"  "%HERE%rayquery.hlsl" || exit /b 1
"%DXC%" -T cs_6_5 -E cs_rq_table -DRQ_TABLE -Fo "%OUT%\rt_cs_rq_table.cso" "%HERE%rayquery.hlsl" || exit /b 1
"%DXC%" -T vs_6_5 -E vs_rq_fs    -Fo "%OUT%\rt_vs_rq_fs.cso"    "%HERE%rayquery.hlsl" || exit /b 1
"%DXC%" -T ps_6_5 -E ps_rq_root  -Fo "%OUT%\rt_ps_rq_root.cso"  "%HERE%rayquery.hlsl" || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_basic.cso"     "%HERE%rt_basic.hlsl"     || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_features.cso"  "%HERE%rt_features.hlsl"  || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_recursion.cso" "%HERE%rt_recursion.hlsl" || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_bench.cso"     "%HERE%rt_bench.hlsl"     || exit /b 1
"%DXC%" -T ps_6_0 -E ps_main -Fo "%OUT%\rt_ps_tonemap.cso" "%HERE%rt_tonemap.hlsl" || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_tex.cso"       "%HERE%rt_tex.hlsl"       || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_stress.cso"    "%HERE%rt_stress.hlsl"    || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_engine.cso"    "%HERE%rt_engine.hlsl"    || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_bigheap.cso"   "%HERE%rt_bigheap.hlsl"   || exit /b 1
"%DXC%" -T vs_6_5 -E vs_gbuf    -Fo "%OUT%\rt_vs_gbuf.cso"       "%HERE%rt_hybrid_gbuf.hlsl"    || exit /b 1
"%DXC%" -T ps_6_5 -E ps_gbuf    -Fo "%OUT%\rt_ps_gbuf.cso"       "%HERE%rt_hybrid_gbuf.hlsl"    || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_hybrid.cso"    "%HERE%rt_hybrid_rt.hlsl" || exit /b 1
"%DXC%" -T cs_6_5 -E cs_denoise -Fo "%OUT%\rt_cs_denoise.cso"    "%HERE%rt_hybrid_denoise.hlsl" || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_loops.cso"     "%HERE%rt_loops.hlsl"       || exit /b 1
"%DXC%" -T lib_6_6 -Fo "%OUT%\rt_lib_sm66.cso"      "%HERE%rt_sm66.hlsl"        || exit /b 1
"%DXC%" -T lib_6_5 -Fo "%OUT%\rt_lib_sm65.cso"      "%HERE%rt_sm65.hlsl"        || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_review.cso"    "%HERE%rt_review_misc.hlsl" || exit /b 1
"%DXC%" -T cs_6_5 -E cs_ind_gen1 -Fo "%OUT%\rt_cs_ind_gen1.cso" "%HERE%rt_ind_gen.hlsl" || exit /b 1
"%DXC%" -T cs_6_5 -E cs_ind_gen2 -Fo "%OUT%\rt_cs_ind_gen2.cso" "%HERE%rt_ind_gen.hlsl" || exit /b 1
"%DXC%" -T lib_6_3 -Fo "%OUT%\rt_lib_null_as.cso"   "%HERE%rt_null_as.hlsl"     || exit /b 1
"%DXC%" -T cs_6_5 -E cs_rq_null -DNULL_AS_CS -Fo "%OUT%\rt_cs_rq_null.cso" "%HERE%rt_null_as.hlsl" || exit /b 1

echo OK: all 25 DXIL blobs compiled into %OUT%
exit /b 0
