#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <initializer_list>
static constexpr unsigned W=8,H=4,RGB=256,RP=64,A=4096,AP=64,LEN=8192,CASES=48;
static const float alphas[8][4]={{0,0,0,0},{.25f,0,0,0},{.5f,0,0,0},{1,0,0,0},{0,.25f,.5f,1},{.25f,.25f,.25f,.25f},{.5f,.5f,.5f,.5f},{1,1,1,1}};
static const unsigned triangles[8]={1,1,1,1,4,4,4,4};
static const float clears[6]={0,.25f,.5f,1,64.f/255,128.f/255};
static IOSurfaceRef make_surface(){
 auto plane=[](unsigned bpe,unsigned pitch,unsigned offset){return @{(__bridge NSString*)kIOSurfacePlaneWidth:@(W),(__bridge NSString*)kIOSurfacePlaneHeight:@(H),(__bridge NSString*)kIOSurfacePlaneBytesPerElement:@(bpe),(__bridge NSString*)kIOSurfacePlaneElementWidth:@1,(__bridge NSString*)kIOSurfacePlaneElementHeight:@1,(__bridge NSString*)kIOSurfacePlaneBytesPerRow:@(pitch),(__bridge NSString*)kIOSurfacePlaneOffset:@(offset),(__bridge NSString*)kIOSurfacePlaneSize:@(pitch*H)};};
 NSDictionary*p=@{(__bridge NSString*)kIOSurfaceWidth:@(W),(__bridge NSString*)kIOSurfaceHeight:@(H),(__bridge NSString*)kIOSurfaceBytesPerElement:@4,(__bridge NSString*)kIOSurfacePixelFormat:@(0x62336138u),(__bridge NSString*)kIOSurfaceAllocSize:@(LEN),(__bridge NSString*)kIOSurfacePlaneInfo:@[plane(4,RP,RGB),plane(1,AP,A)]};
 IOSurfaceRef s=IOSurfaceCreate((__bridge CFDictionaryRef)p);if(!s)abort();
 if(IOSurfaceGetPlaneCount(s)!=2||IOSurfaceGetBytesPerRowOfPlane(s,0)!=RP||IOSurfaceGetBytesPerRowOfPlane(s,1)!=AP||(uint8_t*)IOSurfaceGetBaseAddressOfPlane(s,0)-(uint8_t*)IOSurfaceGetBaseAddress(s)!=RGB||(uint8_t*)IOSurfaceGetBaseAddressOfPlane(s,1)-(uint8_t*)IOSurfaceGetBaseAddress(s)!=A)abort();return s;
}
static void put(FILE*f,const void*p,size_t n){if(fwrite(p,1,n,f)!=n)abort();}
static void u32(FILE*f,uint32_t n){put(f,&n,4);}
int main(int argc,char**argv){@autoreleasepool{
 if(argc!=3){fprintf(stderr,"usage: reference OWNED.METALLIB OUTPUT.BIN\n");return 2;}
 id<MTLDevice>d=MTLCreateSystemDefaultDevice();if(!d)return 2;fprintf(stderr,"device=%s os=%s\n",d.name.UTF8String,NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
 NSError*error=nil;auto l=[d newLibraryWithURL:[NSURL fileURLWithPath:@(argv[1])]error:&error];if(!l){fprintf(stderr,"library=%s\n",error.description.UTF8String);return 2;}
 auto pd=[MTLRenderPipelineDescriptor new];pd.vertexFunction=[l newFunctionWithName:@"cover"];pd.fragmentFunction=[l newFunctionWithName:@"dest_over"];
 pd.colorAttachments[0].pixelFormat=(MTLPixelFormat)550;pd.colorAttachments[0].blendingEnabled=YES;pd.colorAttachments[0].sourceRGBBlendFactor=MTLBlendFactorOneMinusDestinationAlpha;pd.colorAttachments[0].destinationRGBBlendFactor=MTLBlendFactorOne;pd.colorAttachments[0].sourceAlphaBlendFactor=MTLBlendFactorOneMinusDestinationAlpha;pd.colorAttachments[0].destinationAlphaBlendFactor=MTLBlendFactorOne;
 pd.colorAttachments[1].pixelFormat=MTLPixelFormatRGBA16Float;pd.colorAttachments[1].writeMask=MTLColorWriteMaskNone;pd.colorAttachments[2].pixelFormat=MTLPixelFormatR32Float;pd.colorAttachments[2].writeMask=MTLColorWriteMaskNone;
 auto state=[d newRenderPipelineStateWithDescriptor:pd error:&error];if(!state){fprintf(stderr,"pipeline=%s\n",error.description.UTF8String);return 3;}
 auto queue=[d newCommandQueue];auto counter=[d newBufferWithLength:256 options:MTLResourceStorageModeShared];auto params=[d newBufferWithLength:256 options:MTLResourceStorageModeShared];
 FILE*f=fopen(argv[2],"wb");if(!f)return 2;put(f,"TPDOREF1",8);for(unsigned x:{W,H,RGB,RP,A,AP,LEN,CASES})u32(f,x);
 for(unsigned ca=0;ca<6;++ca)for(unsigned seq=0;seq<8;++seq){
  float clear=clears[ca];IOSurfaceRef s=make_surface();IOSurfaceLock(s,0,nullptr);memset(IOSurfaceGetBaseAddress(s),0xa5,LEN);IOSurfaceUnlock(s,0,nullptr);
  auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)550 width:W height:H mipmapped:NO];td.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;td.storageMode=MTLStorageModeShared;
  auto target=[d newTextureWithDescriptor:td iosurface:s plane:0];if(!target){fprintf(stderr,"PF550 IOSurface texture refused\n");return 3;}
  td.pixelFormat=MTLPixelFormatRGBA16Float;auto extra=[d newTextureWithDescriptor:td];td.pixelFormat=MTLPixelFormatR32Float;auto extra2=[d newTextureWithDescriptor:td];if(!extra||!extra2)return 3;
  memset(counter.contents,0xa5,256);*(uint32_t*)counter.contents=0;memcpy(params.contents,alphas[seq],16);
  auto pass=[MTLRenderPassDescriptor renderPassDescriptor];id<MTLTexture>ts[3]={target,extra,extra2};for(unsigned i=0;i<3;++i){pass.colorAttachments[i].texture=ts[i];pass.colorAttachments[i].loadAction=MTLLoadActionClear;pass.colorAttachments[i].storeAction=MTLStoreActionStore;pass.colorAttachments[i].clearColor=i==0?MTLClearColorMake(0,0,0,clear):MTLClearColorMake(.25,.25,.25,.25);}
  auto cb=[queue commandBuffer];auto e=[cb renderCommandEncoderWithDescriptor:pass];[e setRenderPipelineState:state];[e setFragmentBuffer:params offset:0 atIndex:0];[e setFragmentBuffer:counter offset:0 atIndex:1];[e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3*triangles[seq]];[e endEncoding];[cb commit];[cb waitUntilCompleted];if(cb.error){fprintf(stderr,"gpu=%s\n",cb.error.description.UTF8String);return 4;}
  uint32_t n=*(uint32_t*)counter.contents;if(n!=W*H*triangles[seq]){fprintf(stderr,"counter%u expected%u\n",n,W*H*triangles[seq]);return 5;}
  for(unsigned k=4;k<256;++k)if(((uint8_t*)counter.contents)[k]!=0xa5)abort();
  IOSurfaceLock(s,kIOSurfaceLockReadOnly,nullptr);auto bytes=(uint8_t*)IOSurfaceGetBaseAddress(s);unsigned padbad=0;for(unsigned y=0;y<H;++y){for(unsigned x=W*4;x<RP;++x)padbad+=bytes[RGB+y*RP+x]!=0xa5;for(unsigned x=W;x<AP;++x)padbad+=bytes[A+y*AP+x]!=0xa5;}
  u32(f,ca);u32(f,seq);u32(f,triangles[seq]);u32(f,n);put(f,&clear,4);put(f,alphas[seq],16);put(f,bytes,LEN);
  fprintf(stderr,"caseclear%u seq%u tris%u counter%u rgb=%08x alpha=%u padbad=%u\n",ca,seq,triangles[seq],n,*(uint32_t*)(bytes+RGB),bytes[A],padbad);
  IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,nullptr);CFRelease(s);if(padbad){fclose(f);return 6;}
 }
 if(fclose(f))return 2;return 0;
}}
