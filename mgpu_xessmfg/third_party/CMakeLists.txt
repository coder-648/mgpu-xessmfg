# ============================================================================
#  mgpu_xessmfg / third_party / CMakeLists.txt
#  只暴露**外部第三方依赖**的头目录（XeSS/XeLL、Streamline、FFX、DLSS、MinHook）
#  以及本工程自有协议契约 mgpu_shared.h（ABI 规格，不是旧实现）。
#  这里不编译任何东西；运行期 DLL 由部署脚本从 third_party/xess/bin 复制。
# ============================================================================
add_library(mgpu_ext INTERFACE)
target_include_directories(mgpu_ext INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}                    # mgpu_contract/ 跨模块 ABI 头（P0-4）
    ${CMAKE_CURRENT_SOURCE_DIR}/mgpu_shared        # 自有协议契约（windows.h-free）
    ${CMAKE_CURRENT_SOURCE_DIR}/xess/inc
    ${CMAKE_CURRENT_SOURCE_DIR}/streamline/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ffx/api/include
    ${CMAKE_CURRENT_SOURCE_DIR}/ffx/include
    ${CMAKE_CURRENT_SOURCE_DIR}/dlss/include
    ${CMAKE_CURRENT_SOURCE_DIR}/minhook/include
    ${CMAKE_CURRENT_SOURCE_DIR}/minhook/src)
