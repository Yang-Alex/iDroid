//! Compare real PF500 IOSurface Metal captures with runtime's actual two plane images.
use metal2vulkan_runtime::*;

struct Input<'a>(&'a [u8]);
impl<'a> Input<'a> {
    fn bytes(&mut self, n: usize) -> &'a [u8] {
        let (a,b)=self.0.split_at_checked(n).expect("truncated reference");self.0=b;a
    }
    fn u32(&mut self)->u32 {u32::from_le_bytes(self.bytes(4).try_into().unwrap())}
}
fn pipeline(d:&Device,lib:&Library,name:&str)->ComputePipelineState {
    let f=lib.function(name).expect("kernel");
    d.new_compute_pipeline_state(&ComputePipelineDescriptor::new(StageSource::Function(
        FunctionDescriptor::new(f))),|s|Ok(s.iter().enumerate().map(|(i,s)|
            if matches!(s,NumberedSampler::Write) {0} else {i as u32+1}).collect())).expect("pipeline")
}
fn run(d:&Device,p:&ComputePipelineState,t:&Texture,at:&Buffer,out:&Buffer,n:u32) {
    let q=d.new_command_queue(1).expect("queue");let c=q.command_buffer().expect("commands");
    let mut e=c.compute_command_encoder(DispatchType::Serial).expect("encoder");
    e.set_compute_pipeline_state(p).expect("pipeline");e.set_texture(Some(t),0).expect("texture");
    e.set_buffer(Some(at),0,0).expect("coordinates");e.set_buffer(Some(out),0,1).expect("output");
    e.dispatch_threads([n,1,1],[16,1,1]).expect("dispatch");e.end_encoding();
    c.commit().expect("commit");c.wait_until_completed().expect("complete");
    assert!(c.error().is_none(),"{:?}",c.error());
}
fn check(d:&Device,lib:&Library,reference:&[u8]) {
    let mut input=Input(reference);assert_eq!(input.bytes(8),b"Y420REF1");
    let cases=input.u32();let positions=input.u32();let reads=input.u32();
    assert_eq!((cases,positions,reads),(8,768,252));
    let bytes=input.bytes(4096);let coordinates=input.bytes(positions as usize*8);
    let _indices=d.grant_indices(IndexClass::Texture,1,1).expect("index");
    let _samplers=d.grant_indices(IndexClass::Sampler,1,16).expect("constexpr sampler indices");
    let block=d.take_block(MemoryClass::Shared,98304).expect("block");
    let planes=d.new_buffer(block.id,0,4096,Some(0)).expect("plane bytes");
    let at=d.new_buffer(block.id,8192,coordinates.len() as u64,Some(0)).expect("coordinate buffer");
    let out=d.new_buffer(block.id,16384,positions as u64*5*16,Some(0)).expect("output buffer");
    // SAFETY: idle Shared buffers hold the copied fixed-length input slices.
    unsafe {planes.contents().unwrap().as_ptr().copy_from_nonoverlapping(bytes.as_ptr(),bytes.len());
        at.contents().unwrap().as_ptr().copy_from_nonoverlapping(coordinates.as_ptr(),coordinates.len());}
    let read_pipe=pipeline(d,lib,"y420_reads");let sample_pipe=pipeline(d,lib,"y420_samples");
    let mut bad=0usize;
    for _ in 0..cases {
        let range=input.u32();let matrix=input.u32();
        let expected_read=input.bytes(reads as usize*16);
        let expected_sample=input.bytes(positions as usize*5*16);
        let mut desc=TextureDescriptor::new(TextureType::Type2D,PixelFormat::YCBCR84202P,16,12);
        desc.usage=TextureUsage::SHADER_READ;
        let range_value=match range {0=>YCbCrRange::Full,1=>YCbCrRange::Video,_=>panic!("range")};
        let matrix_value=match matrix {0|1=>YCbCrMatrix::Bt601,2=>YCbCrMatrix::Bt709,
            3=>YCbCrMatrix::Bt2020,_=>panic!("matrix")};
        let t=planes.new_ycbcr_texture(&desc,Some(1),[(64,64),(1024,64)],
            (range_value,matrix_value)).expect("two-plane PF500 texture");
        run(d,&read_pipe,&t,&at,&out,reads);
        // SAFETY: completed dispatch filled these Shared output bytes.
        let got=unsafe {std::slice::from_raw_parts(out.contents().unwrap().as_ptr(),expected_read.len())};
        let mut read_bad=0;let mut by_lane=[0usize;4];
        for (i,(g,r)) in got.chunks_exact(4).zip(expected_read.chunks_exact(4)).enumerate() {
            if g!=r { if read_bad<3 {eprintln!("read range{range} matrix{matrix} lane{i}: {:?} != {:?}",
                f32::from_le_bytes(g.try_into().unwrap()),f32::from_le_bytes(r.try_into().unwrap()));}
                read_bad+=1;by_lane[i%4]+=1; }
        }
        if range==0 && matrix==0 {
            println!("read mismatch lanes {by_lane:?}");
            for i in 0..8 {
                let actual:Vec<_>=got[i*16..i*16+16].chunks_exact(4).map(|x|
                    f32::from_le_bytes(x.try_into().unwrap())).collect();
                println!("read pixel{i}={actual:?}");
            }
            // SAFETY: all previous work completed; sixteen bytes fit the idle coordinate buffer.
            unsafe {at.contents().unwrap().cast::<[i32;4]>().as_ptr().write([29,96,28,0]);}
            let math=pipeline(d,lib,"y420_signed_math");run(d,&math,&t,&at,&out,1);
            // SAFETY: the diagnostic dispatch completed and wrote three int4s.
            let ints=unsafe {std::slice::from_raw_parts(out.contents().unwrap().cast::<[i32;4]>().as_ptr(),3)};
            println!("independent signed vector arithmetic={ints:?}");
            // SAFETY: restore the actual coordinate bytes before the next dispatch.
            unsafe {at.contents().unwrap().as_ptr().copy_from_nonoverlapping(coordinates.as_ptr(),16);}
        }
        run(d,&sample_pipe,&t,&at,&out,positions);
        // SAFETY: completed dispatch filled these Shared output bytes.
        let got=unsafe {std::slice::from_raw_parts(out.contents().unwrap().as_ptr(),expected_sample.len())};
        let mut maxima=[0.0f32;5];let mut sample_bad=[0usize;5];
        for (i,(g,r)) in got.chunks_exact(4).zip(expected_sample.chunks_exact(4)).enumerate() {
            let g=f32::from_le_bytes(g.try_into().unwrap());let r=f32::from_le_bytes(r.try_into().unwrap());
            let mode=(i/4)%5;let error=(g-r).abs();maxima[mode]=maxima[mode].max(error);
            let tolerance=if mode==0 {0.0} else {1.0/512.0};
            if !g.is_finite() || error>tolerance {if sample_bad[mode]<1 {eprintln!(
                "sample range{range} matrix{matrix} mode{mode} pos{} lane{}: {g} != {r}",i/20,i%4);}
                sample_bad[mode]+=1;}
        }
        println!("range{range} matrix{matrix}: read_bad={read_bad}, sample_bad={sample_bad:?}, max_error={maxima:?}");
        bad+=read_bad+sample_bad.iter().sum::<usize>();
    }
    assert!(input.0.is_empty(),"trailing reference data");
    assert_eq!(bad,0,"PF500 Metal comparison mismatches");
    println!("PASS: PF500 real-plane reads/nearest and converted bilinear samples against independent Metal IOSurface reference");
}
fn main() {
    let mut args=std::env::args().skip(1);let shader=args.next().expect("check.metallib");
    let reference=args.next().expect("reference.bin");assert!(args.next().is_none());
    let library=Library::from_metallib(&std::fs::read(shader).expect("metallib")).expect("library");
    let bytes=std::fs::read(reference).expect("reference");
    let instance=Instance::new(&[]).expect("instance");
    for p in instance.physical_devices().expect("devices") {
        let d=Device::new(&p,DeviceOptions::default()).expect("device");check(&d,&library,&bytes);
    }
}
