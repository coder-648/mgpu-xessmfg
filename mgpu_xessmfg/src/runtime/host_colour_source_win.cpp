// ============================================================================
//  mgpu_xessmfg / src / runtime / host_colour_source_win.cpp
//  ★ 2026-12-18：颜色来源工厂（唯一知道两个具体实现的地方）。
//  具体实现分别在 host_colour_wgc_win.cpp / host_colour_stream_win.cpp。
// ============================================================================
#include "mgpu/runtime/colour_source.h"
#ifdef _WIN32
namespace mgpu::host {

// 具体类工厂（实现文件内定义；不互相 include）。
std::unique_ptr<IColourSource> make_wgc_colour_source();
std::unique_ptr<IColourSource> make_stream_colour_source();

std::unique_ptr<IColourSource> make_colour_source(ColourProto proto) {
    if (proto == ColourProto::Stream) { return make_stream_colour_source(); }
    return make_wgc_colour_source();
}

}  // namespace mgpu::host
#endif  // _WIN32
