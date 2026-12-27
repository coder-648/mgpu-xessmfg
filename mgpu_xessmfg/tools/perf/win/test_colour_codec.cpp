#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <vector>
#include "mgpu/fg/fr_codec_win.h"
using Microsoft::WRL::ComPtr;
using mgpu::fg::FrCodecGpu;
static ComPtr<ID3D12Device> g_dev; static ComPtr<ID3D12CommandQueue> g_q; static ComPtr<ID3D12Fence> g_f; static UINT64 g_fv=0; static HANDLE g_ev=nullptr;
static ComPtr<ID3D12CommandAllocator> g_al; static ComPtr<ID3D12GraphicsCommandList> g_cl;
static void wait(){ if(g_f->GetCompletedValue()<g_fv){ g_f->SetEventOnCompletion(g_fv,g_ev); WaitForSingleObject(g_ev,5000);} }
int main(){
  D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
  if(FAILED(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&g_dev)))){printf("dev fail\n");return 1;}
  g_dev->CreateCommandQueue(&qd,IID_PPV_ARGS(&g_q));
  g_dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&g_f)); g_ev=CreateEventW(nullptr,FALSE,FALSE,nullptr);
  g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&g_al));
  g_dev->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,g_al.Get(),nullptr,IID_PPV_ARGS(&g_cl));
  const uint32_t W=256,H=144;
  auto mkR10=[&](ComPtr<ID3D12Resource>& r){ D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT; D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=W; d.Height=H; d.DepthOrArraySize=1; d.MipLevels=1; d.Format=DXGI_FORMAT_R10G10B10A2_UNORM; d.SampleDesc.Count=1; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; d.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN; (void)g_dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&r)); };
  ComPtr<ID3D12Resource> src,dst; mkR10(src); mkR10(dst);
  const uint64_t slotBytes=FrCodecGpu::bytes(W,H);
  HANDLE fmap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)slotBytes, nullptr);
  ComPtr<ID3D12Device3> d3; g_dev->QueryInterface(IID_PPV_ARGS(&d3));
  ComPtr<ID3D12Heap> heap; HRESULT hhr = d3 ? d3->OpenExistingHeapFromFileMapping(fmap, IID_PPV_ARGS(&heap)) : E_FAIL;
  printf("heap hr=0x%08lX map=%p
", (unsigned long)hhr, fmap);
  D3D12_RESOURCE_DESC bd{}; bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=slotBytes; bd.Height=1; bd.DepthOrArraySize=1; bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags=D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER|D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> slot; (void)g_dev->CreatePlacedResource(heap.Get(),0,&bd,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&slot));
  std::vector<uint32_t> px(W*H); for(uint32_t i=0;i<W*H;++i){ uint32_t x=i%W,y=i/W; px[i]= ((x&1)?0x3FFu:0u) | (((y&1)?0x3FFu:0u)<<10) | (0x200u<<20) | (3u<<30); }
  const UINT pitch=(W*4+255)&~255u;
  ComPtr<ID3D12Resource> up; D3D12_HEAP_PROPERTIES hu{}; hu.Type=D3D12_HEAP_TYPE_UPLOAD; D3D12_RESOURCE_DESC ud{}; ud.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; ud.Width=(uint64_t)pitch*H; ud.Height=1; ud.DepthOrArraySize=1; ud.MipLevels=1; ud.Format=DXGI_FORMAT_UNKNOWN; ud.SampleDesc.Count=1; ud.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; (void)g_dev->CreateCommittedResource(&hu,D3D12_HEAP_FLAG_NONE,&ud,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&up));
  void* pp=nullptr; up->Map(0,nullptr,&pp); memset(pp,0,pitch*H); for(uint32_t y=0;y<H;++y) memcpy((uint8_t*)pp+(size_t)y*pitch, &px[(size_t)y*W], W*4); up->Unmap(0,nullptr);
  ComPtr<ID3D12Resource> rb; D3D12_HEAP_PROPERTIES hr{}; hr.Type=D3D12_HEAP_TYPE_READBACK; D3D12_RESOURCE_DESC rd{}; rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width=(uint64_t)pitch*H; rd.Height=1; rd.DepthOrArraySize=1; rd.MipLevels=1; rd.Format=DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count=1; rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; (void)g_dev->CreateCommittedResource(&hr,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb));
  FrCodecGpu c; std::string err; if(!c.init(g_dev.Get(), std::string("dummy"), &err)){ printf("codec init fail %s\n", err.c_str()); return 2; }
  D3D12_RESOURCE_BARRIER b0{}; b0.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b0.Transition.pResource=src.Get(); b0.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b0.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON; b0.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST; g_cl->ResourceBarrier(1,&b0);
  D3D12_TEXTURE_COPY_LOCATION uloc{};
  uloc.pResource = up.Get();
  uloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  uloc.PlacedFootprint.Offset = 0;
  uloc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  uloc.PlacedFootprint.Footprint.Width = W;
  uloc.PlacedFootprint.Footprint.Height = H;
  uloc.PlacedFootprint.Footprint.Depth = 1;
  uloc.PlacedFootprint.Footprint.RowPitch = pitch;
  D3D12_TEXTURE_COPY_LOCATION srcLoc{};
  srcLoc.pResource = src.Get();
  srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  srcLoc.SubresourceIndex = 0;
  g_cl->CopyTextureRegion(&srcLoc, 0, 0, 0, &uloc, nullptr);
  D3D12_RESOURCE_BARRIER b{}; b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource=src.Get(); b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON; g_cl->ResourceBarrier(1,&b);
  bool enc=c.encode_colour_direct(g_cl.Get(),src.Get(),(uint32_t)D3D12_RESOURCE_STATE_COMMON,slot.Get(),W,H);
  bool dec=c.decode(g_cl.Get(),slot.Get(),dst.Get(),W,H,false,false,true);
  D3D12_RESOURCE_BARRIER b2{}; b2.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b2.Transition.pResource=dst.Get(); b2.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b2.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON; b2.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE; g_cl->ResourceBarrier(1,&b2);
  D3D12_TEXTURE_COPY_LOCATION dloc{}; dloc.pResource=rb.Get(); dloc.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dloc.PlacedFootprint.Offset=0; dloc.PlacedFootprint.Footprint.Format=DXGI_FORMAT_R10G10B10A2_UNORM; dloc.PlacedFootprint.Footprint.Width=W; dloc.PlacedFootprint.Footprint.Height=H; dloc.PlacedFootprint.Footprint.Depth=1; dloc.PlacedFootprint.Footprint.RowPitch=pitch;
  D3D12_TEXTURE_COPY_LOCATION sloc{}; sloc.pResource=dst.Get(); sloc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; sloc.SubresourceIndex=0;
  g_cl->CopyTextureRegion(&dloc,0,0,0,&sloc,nullptr);
  g_cl->Close(); ID3D12CommandList* ls[1]={g_cl.Get()}; g_q->ExecuteCommandLists(1,ls); ++g_fv; g_q->Signal(g_f.Get(),g_fv); wait();
  void* rp=nullptr; rb->Map(0,nullptr,&rp); uint32_t* w=(uint32_t*)rp;
  uint32_t nz=0; for(uint32_t i=0;i<W*3;++i) if(((w[i/W*(pitch/4)+i%W])!=0)) ++nz;
  printf("enc=%d dec=%d px0=%08X px1=%08X px2=%08X nz=%u\n", enc?1:0, dec?1:0, w[0],w[1],w[2],nz);
  return 0;
}
