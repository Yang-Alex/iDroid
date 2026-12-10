// Independent Metal reference: real PF500 textures over real 420f/420v IOSurfaces.
// No firmware or app data is opened. Output is a bounded binary fixture.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>

enum { W=16, H=12, PITCH=64, LUMA=64, CHROMA=1024, LENGTH=4096, POS=768, READS=252 };
static void put32(FILE *f, uint32_t v) { if (fwrite(&v,4,1,f)!=1) abort(); }
static void put(FILE *f,const void *v,size_t n) { if(fwrite(v,1,n,f)!=n) abort(); }
static IOSurfaceRef surface(uint32_t fourcc, unsigned matrix) {
    NSDictionary *y=@{(__bridge NSString*)kIOSurfacePlaneWidth:@(W),
        (__bridge NSString*)kIOSurfacePlaneHeight:@(H),
        (__bridge NSString*)kIOSurfacePlaneBytesPerRow:@(PITCH),
        (__bridge NSString*)kIOSurfacePlaneOffset:@(LUMA),
        (__bridge NSString*)kIOSurfacePlaneSize:@(PITCH*H),
        (__bridge NSString*)kIOSurfacePlaneBytesPerElement:@1,
        (__bridge NSString*)kIOSurfacePlaneElementWidth:@1,
        (__bridge NSString*)kIOSurfacePlaneElementHeight:@1};
    NSDictionary *uv=@{(__bridge NSString*)kIOSurfacePlaneWidth:@(W/2),
        (__bridge NSString*)kIOSurfacePlaneHeight:@(H/2),
        (__bridge NSString*)kIOSurfacePlaneBytesPerRow:@(PITCH),
        (__bridge NSString*)kIOSurfacePlaneOffset:@(CHROMA),
        (__bridge NSString*)kIOSurfacePlaneSize:@(PITCH*H/2),
        (__bridge NSString*)kIOSurfacePlaneBytesPerElement:@2,
        (__bridge NSString*)kIOSurfacePlaneElementWidth:@1,
        (__bridge NSString*)kIOSurfacePlaneElementHeight:@1};
    NSDictionary *d=@{(__bridge NSString*)kIOSurfaceWidth:@(W),
        (__bridge NSString*)kIOSurfaceHeight:@(H),
        (__bridge NSString*)kIOSurfaceBytesPerElement:@1,
        (__bridge NSString*)kIOSurfacePixelFormat:@(fourcc),
        (__bridge NSString*)kIOSurfaceAllocSize:@(LENGTH),
        (__bridge NSString*)kIOSurfacePlaneInfo:@[y,uv]};
    IOSurfaceRef s=IOSurfaceCreate((__bridge CFDictionaryRef)d);
    if(!s || (uint8_t*)IOSurfaceGetBaseAddressOfPlane(s,0)-(uint8_t*)IOSurfaceGetBaseAddress(s)!=LUMA || (uint8_t*)IOSurfaceGetBaseAddressOfPlane(s,1)-(uint8_t*)IOSurfaceGetBaseAddress(s)!=CHROMA ||
       IOSurfaceGetBytesPerRowOfPlane(s,0)!=PITCH || IOSurfaceGetBytesPerRowOfPlane(s,1)!=PITCH) abort();
    if(matrix) {
        CFStringRef names[]={CFSTR(""),CFSTR("ITU_R_601_4"),CFSTR("ITU_R_709_2"),CFSTR("ITU_R_2020")};
        IOSurfaceSetValue(s, CFSTR("IOSurfaceYCbCrMatrix"), names[matrix]);
    }
    return s;
}
static void run(id<MTLCommandQueue> q,id<MTLComputePipelineState> p,id<MTLTexture> t,
                id<MTLBuffer> at,id<MTLBuffer> out,unsigned count) {
    id<MTLCommandBuffer> c=[q commandBuffer]; id<MTLComputeCommandEncoder> e=[c computeCommandEncoder];
    [e setComputePipelineState:p]; [e setTexture:t atIndex:0];
    [e setBuffer:at offset:0 atIndex:0]; [e setBuffer:out offset:0 atIndex:1];
    [e dispatchThreads:MTLSizeMake(count,1,1) threadsPerThreadgroup:MTLSizeMake(16,1,1)];
    [e endEncoding]; [c commit]; [c waitUntilCompleted];
    if(c.error) { fprintf(stderr,"GPU error: %s\n",c.error.description.UTF8String); abort(); }
}
int main(int argc,const char **argv) { @autoreleasepool {
    if(argc!=3) { fprintf(stderr,"usage: reference CHECK.METAL OUT.BIN\n");return 2; }
    id<MTLDevice> d=MTLCreateSystemDefaultDevice(); if(!d) return 1;
    fprintf(stderr,"Metal reference: %s / %s\n",d.name.UTF8String,
            NSProcessInfo.processInfo.operatingSystemVersionString.UTF8String);
    NSError *error=nil;
    NSString *source=[NSString stringWithContentsOfFile:@(argv[1]) encoding:NSUTF8StringEncoding error:&error];
    MTLCompileOptions *options=[MTLCompileOptions new]; options.mathMode=MTLMathModeSafe;
    id<MTLLibrary> lib=[d newLibraryWithSource:source options:options error:&error];
    if(!lib) { fprintf(stderr,"compile: %s\n",error.description.UTF8String);return 1; }
    id<MTLComputePipelineState> reads=[d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"y420_reads"] error:&error];
    id<MTLComputePipelineState> samples=[d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"y420_samples"] error:&error];
    if(!reads||!samples) return 1;
    uint8_t bytes[LENGTH]; uint32_t rng=2026;
    for(unsigned i=0;i<LENGTH;i++) { rng=rng*1664525u+1013904223u;bytes[i]=rng>>24; }
    float coords[POS][2];
    for(unsigned i=0;i<POS;i++) { coords[i][0]=((float)(i%32)-5.25f)/21.0f;
        coords[i][1]=((float)(i/32)-3.375f)/16.0f; }
    id<MTLBuffer> at=[d newBufferWithBytes:coords length:sizeof(coords) options:MTLResourceStorageModeShared];
    id<MTLBuffer> out=[d newBufferWithLength:POS*5*16 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> q=[d newCommandQueue]; FILE *f=fopen(argv[2],"wb");if(!f) return 1;
    put(f,"Y420REF1",8);put32(f,8);put32(f,POS);put32(f,READS);put(f,bytes,sizeof(bytes));put(f,coords,sizeof(coords));
    for(unsigned range=0;range<2;range++) for(unsigned matrix=0;matrix<4;matrix++) {
        IOSurfaceRef s=surface(range ? '420v':'420f',matrix); IOSurfaceLock(s,0,NULL);
        memcpy(IOSurfaceGetBaseAddress(s),bytes,LENGTH); IOSurfaceUnlock(s,0,NULL);
        MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500 width:W height:H mipmapped:NO];
        td.usage=MTLTextureUsageShaderRead;td.storageMode=MTLStorageModeShared;
        id<MTLTexture> t=[d newTextureWithDescriptor:td iosurface:s plane:0];if(!t) abort();
        put32(f,range);put32(f,matrix);
        run(q,reads,t,at,out,READS);put(f,out.contents,READS*16);
        run(q,samples,t,at,out,POS);put(f,out.contents,POS*5*16);
        fprintf(stderr,"captured %s matrix%u\n",range?"420v":"420f",matrix);CFRelease(s);
    }
    if(fclose(f)) return 1; return 0;
} }
