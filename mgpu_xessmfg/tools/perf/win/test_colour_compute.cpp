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
int main(){
  ComPtr<ID3D12Device> dev; if(FAILED(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_12_0,IID_PPV_ARGS(&dev)))){printf("dev fail\n");return 1;}
  D3D12_COMMAND_QUEUE_DESC qd{}; qd.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
  ComPtr<ID3D12CommandQueue> dq; dev->CreateCommandQueue(&qd,IID_PPV_ARGS(&dq));
  qd.Type=D3D12_COMMAND_LIST_TYPE_COMPUTE; ComPtr<ID3D12CommandQueue> cq; dev->CreateCommandQueue(&qd,IID_PPV_ARGS(&cq));
  ComPtr<ID3D12Fence> f1,f2; dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&f1)); dev->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&f2));
  HANDLE ev=CreateEventW(nullptr,FALSE,FALSE,nullptr); UINT64 v1=0,v2=0;
  auto waitf=[&](ComPtr<ID3D12Fence>& f, UINT64 v){ if(f->GetCompletedValue()<v){ f->SetEventOnCompletion(v,ev); WaitForSingleObject(ev,5000);} };
  const uint32_t W=256,H=144; const UINT pitch=(W*4+255)&~255u;
  auto mkR10=[&](ComPtr<ID3D12Resource>& r){ D3D12_HEAP_PROPERTIES hp{}; hp.Type=D3D12_HEAP_TYPE_DEFAULT; D3D12_RESOURCE_DESC d{}; d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D; d.Width=W; d.Height=H; d.DepthOrArraySize=1; d.MipLevels=1; d.Format=DXGI_FORMAT_R10G10B10A2_UNORM; d.SampleDesc.Count=1; d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS; (void)dev->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&r)); };
  ComPtr<ID3D12Resource> src,dst; mkR10(src); mkR10(dst);
  const uint64_t slotBytes=FrCodecGpu::bytes(W,H);
  HANDLE fmap=CreateFileMappingA(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,(DWORD)slotBytes,nullptr);
  ComPtr<ID3D12Device3> d3; dev->QueryInterface(IID_PPV_ARGS(&d3));
  ComPtr<ID3D12Heap> heap; d3->OpenExistingHeapFromFileMapping(fmap,IID_PPV_ARGS(&heap));
  D3D12_RESOURCE_DESC bd{}; bd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width=slotBytes; bd.Height=1; bd.DepthOrArraySize=1; bd.MipLevels=1; bd.Format=DXGI_FORMAT_UNKNOWN; bd.SampleDesc.Count=1; bd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR; bd.Flags=D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER|D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> slot; dev->CreatePlacedResource(heap.Get(),0,&bd,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&slot));
  std::vector<uint32_t> px(W*H); for(uint32_t i=0;i<W*H;++i){ uint32_t x=i%W,y=i/W; px[i]=((x&1)?0x3FFu:0u)|(((y&1)?0x3FFu:0u)<<10)|(0x200u<<20)|(3u<<30); }
  D3D12_HEAP_PROPERTIES hu{}; hu.Type=D3D12_HEAP_TYPE_UPLOAD; D3D12_RESOURCE_DESC ud{}; ud.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; ud.Width=(uint64_t)pitch*H; ud.Height=1; ud.DepthOrArraySize=1; ud.MipLevels=1; ud.Format=DXGI_FORMAT_UNKNOWN; ud.SampleDesc.Count=1; ud.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> up; dev->CreateCommittedResource(&hu,D3D12_HEAP_FLAG_NONE,&ud,D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&up));
  void* pp=nullptr; up->Map(0,nullptr,&pp); memset(pp,0,pitch*H); for(uint32_t y=0;y<H;++y) memcpy((uint8_t*)pp+(size_t)y*pitch,&px[(size_t)y*W],W*4); up->Unmap(0,nullptr);
  D3D12_HEAP_PROPERTIES hr{}; hr.Type=D3D12_HEAP_TYPE_READBACK; D3D12_RESOURCE_DESC rd{}; rd.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER; rd.Width=(uint64_t)pitch*H; rd.Height=1; rd.DepthOrArraySize=1; rd.MipLevels=1; rd.Format=DXGI_FORMAT_UNKNOWN; rd.SampleDesc.Count=1; rd.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  ComPtr<ID3D12Resource> rb; dev->CreateCommittedResource(&hr,D3D12_HEAP_FLAG_NONE,&rd,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&rb));
  ComPtr<ID3D12CommandAllocator> da; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&da));
  ComPtr<ID3D12GraphicsCommandList> dl; dev->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,da.Get(),nullptr,IID_PPV_ARGS(&dl));
  D3D12_RESOURCE_BARRIER b0{}; b0.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b0.Transition.pResource=src.Get(); b0.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b0.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON; b0.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST; dl->ResourceBarrier(1,&b0);
  D3D12_TEXTURE_COPY_LOCATION uloc{}; uloc.pResource=up.Get(); uloc.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; uloc.PlacedFootprint.Footprint.Format=DXGI_FORMAT_R10G10B10A2_UNORM; uloc.PlacedFootprint.Footprint.Width=W; uloc.PlacedFootprint.Footprint.Height=H; uloc.PlacedFootprint.Footprint.Depth=1; uloc.PlacedFootprint.Footprint.RowPitch=pitch;
  D3D12_TEXTURE_COPY_LOCATION sloc{}; sloc.pResource=src.Get(); sloc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dl->CopyTextureRegion(&sloc,0,0,0,&uloc,nullptr);
  D3D12_RESOURCE_BARRIER b{}; b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource=src.Get(); b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b.Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON; dl->ResourceBarrier(1,&b);
  dl->Close(); { ID3D12CommandList* ls[1]={dl.Get()}; dq->ExecuteCommandLists(1,ls); ++v1; dq->Signal(f1.Get(),v1); waitf(f1,v1); }
  FrCodecGpu c; std::string err; if(!c.init(dev.Get(), std::string("dummy"), &err)){ printf("init fail %s\n", err.c_str()); return 2; }
  ComPtr<ID3D12CommandAllocator> ca; dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE,IID_PPV_ARGS(&ca));
  ComPtr<ID3D12GraphicsCommandList> cl; dev->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_COMPUTE,ca.Get(),nullptr,IID_PPV_ARGS(&cl));
  bool enc=c.encode_colour_direct(cl.Get(),src.Get(),(uint32_t)D3D12_RESOURCE_STATE_COMMON,slot.Get(),W,H);
  bool dec=c.decode(cl.Get(),slot.Get(),dst.Get(),W,H,false,false,true);
  cl->Close(); { ID3D12CommandList* ls[1]={cl.Get()}; cq->ExecuteCommandLists(1,ls); ++v2; cq->Signal(f2.Get(),v2); waitf(f2,v2); }
  (void)da->Reset(); (void)dl->Reset(da.Get(),nullptr);
  D3D12_RESOURCE_BARRIER b2{}; b2.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b2.Transition.pResource=dst.Get(); b2.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; b2.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON; b2.Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE; dl->ResourceBarrier(1,&b2);
  D3D12_TEXTURE_COPY_LOCATION rloc{}; rloc.pResource=rb.Get(); rloc.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; rloc.PlacedFootprint.Footprint.Format=DXGI_FORMAT_R10G10B10A2_UNORM; rloc.PlacedFootprint.Footprint.Width=W; rloc.PlacedFootprint.Footprint.Height=H; rloc.PlacedFootprint.Footprint.Depth=1; rloc.PlacedFootprint.Footprint.RowPitch=pitch;
  D3D12_TEXTURE_COPY_LOCATION dloc{}; dloc.pResource=dst.Get(); dloc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  dl->CopyTextureRegion(&rloc,0,0,0,&dloc,nullptr);
  dl->Close(); { ID3D12CommandList* ls[1]={dl.Get()}; dq->ExecuteCommandLists(1,ls); ++v1; dq->Signal(f1.Get(),v1); waitf(f1,v1); }
  void* rp=nullptr; rb->Map(0,nullptr,&rp); const uint32_t* w=(const uint32_t*)rp;
  printf("enc=%d dec=%d px0=%08X px1=%08X px2=%08X\n", enc?1:0, dec?1:0, w[0], w[1], w[2]);
  return 0;
}
