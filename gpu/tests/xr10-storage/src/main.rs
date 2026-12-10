//! An isolated GPU pixel check. It creates only its own temporary Vulkan resources.
use metal2vulkan_runtime::*;
use std::time::Instant;

fn pipeline(d: &Device, lib: &Library, name: &str) -> ComputePipelineState {
    let f = lib.function(name).expect("kernel");
    let desc = ComputePipelineDescriptor::new(StageSource::Function(FunctionDescriptor::new(f)));
    d.new_compute_pipeline_state(&desc, |s| Ok(vec![0; s.len()])).expect("pipeline")
}

fn dispatch(d: &Device, p: &ComputePipelineState, texture: &Texture, buffer: &Buffer,
            grid: [u32; 3], times: usize) -> (u64, f64) {
    let q = d.new_command_queue(1).expect("queue");
    let c = q.command_buffer().expect("commands");
    let mut e = c.compute_command_encoder(DispatchType::Serial).expect("encoder");
    e.set_compute_pipeline_state(p).expect("set pipeline");
    e.set_texture(Some(texture), 0).expect("set texture");
    e.set_buffer(Some(buffer), 0, 0).expect("set buffer");
    for _ in 0..times {
        e.dispatch_threads(grid, [8, 1, 1]).expect("dispatch");
    }
    e.end_encoding();
    let start = Instant::now();
    c.commit().expect("commit");
    c.wait_until_completed().expect("completed");
    assert!(c.error().is_none(), "{:?}", c.error());
    (c.gpu_end_time().saturating_sub(c.gpu_start_time()), start.elapsed().as_secs_f64())
}

fn code(v: f32, alpha: bool) -> u32 {
    let v = if v.is_nan() { 0.0 } else { v };
    if alpha { (v.clamp(0.0, 1.0) * 255.0).round_ties_even() as u32 }
    else { ((v.clamp((-384.0 / 510.0) as f32, (639.0 / 510.0) as f32) * 510.0)
            .round_ties_even() + 384.0) as u32 }
}

fn check(d: &Device, lib: &Library) {
    let _indices = d.grant_indices(IndexClass::Texture, 1, 4).expect("indices");
    let block = d.take_block(MemoryClass::Shared, 16384).expect("shared block");
    let input = d.new_buffer(block.id, 0, 256, Some(0)).expect("input");
    let output = d.new_buffer(block.id, 256, 256, Some(0)).expect("output");
    let mut values = [[0.0f32; 4]; 16];
    let candidates = [-2.0, -0.75, -0.5, -0.25, 0.0, 0.25, 0.5, 0.75,
                      1.0, 1.25, 2.0, f32::NAN, f32::INFINITY, f32::NEG_INFINITY,
                      0.5 / 510.0, 1.5 / 510.0];
    for i in 0..16 { values[i] = [candidates[i], candidates[(i + 3) % 16],
                                candidates[(i + 7) % 16], candidates[(i + 11) % 16]]; }
    // SAFETY: 16 float4 values fit the idle Shared input buffer.
    unsafe { input.contents().unwrap().cast::<[f32; 4]>().as_ptr()
        .copy_from_nonoverlapping(values.as_ptr(), 16); }
    let write = pipeline(d, lib, "xr10_write");
    let read = pipeline(d, lib, "xr10_read");
    let mut desc = TextureDescriptor::new(TextureType::Type2D, PixelFormat::RGB10A82PXR10, 16, 1);
    desc.usage = TextureUsage::SHADER_READ | TextureUsage::SHADER_WRITE | TextureUsage::RENDER_TARGET;
    let texture = d.new_texture(&desc, Some(1)).expect("XR10 texture");
    // The second row and last sixteen columns are out of bounds, and must drop both planes.
    dispatch(d, &write, &texture, &input, [32, 2, 1], 1);
    dispatch(d, &read, &texture, &output, [16, 1, 1], 1);
    let mut raw = [0u8; 64];
    texture.get_bytes(&mut raw, 64, 64, Region { origin: [0; 3], size: [16, 1, 1] }, 0, 0)
        .expect("RGB words");
    // SAFETY: the read dispatch completed; sixteen float4 values fill the output.
    let got = unsafe { std::slice::from_raw_parts(output.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 16) };
    for i in 0..16 {
        let c = values[i].map(|v| code(v, false));
        let word = u32::from_le_bytes(raw[4 * i..4 * i + 4].try_into().unwrap());
        let expected = c[0] << 20 | c[1] << 10 | c[2];
        assert_eq!(word, expected, "RGB pixel {i}");
        for lane in 0..3 {
            let value = (f64::from(c[lane]) - 384.0) / 510.0;
            assert!((f64::from(got[i][lane]) - value).abs() < 2e-6,
                    "RGB read pixel {i} lane {lane}: {:?}", got[i]);
        }
        let alpha = code(values[i][3], true);
        assert_eq!((got[i][3] * 255.0).round() as u32, alpha, "alpha pixel {i}");
    }
    println!("PASS: XR10 RGB words, alpha plane, signed/HDR/NaN/tie inputs, bounds");
    // Alternate distinct alpha writes with reads in one encoder. A missing barrier
    // or an omitted alpha-plane access changes an earlier phase's captured value.
    let phase_write = pipeline(d, lib, "xr10_write_phase");
    let ordered = d.new_buffer(block.id, 512, 8192, Some(0)).expect("ordered output");
    let q = d.new_command_queue(1).expect("queue");
    let c = q.command_buffer().expect("commands");
    let mut e = c.compute_command_encoder(DispatchType::Serial).expect("encoder");
    e.set_texture(Some(&texture), 0).expect("texture");
    for phase in 0..32u32 {
        e.set_compute_pipeline_state(&phase_write).expect("phase writer");
        e.set_buffer(Some(&input), 0, 0).expect("phase input");
        e.set_bytes(&phase.to_le_bytes(), 1).expect("phase number");
        e.dispatch_threads([16, 1, 1], [8, 1, 1]).expect("phase write");
        e.set_compute_pipeline_state(&read).expect("reader");
        e.set_buffer(Some(&ordered), u64::from(phase) * 256, 0).expect("phase output");
        e.dispatch_threads([16, 1, 1], [8, 1, 1]).expect("phase read");
    }
    e.end_encoding();
    c.commit().expect("ordered commit");
    c.wait_until_completed().expect("ordered completion");
    assert!(c.error().is_none(), "{:?}", c.error());
    // SAFETY: all writes completed and the Shared buffer holds these 512 float4 values.
    let got = unsafe { std::slice::from_raw_parts(ordered.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 512) };
    for phase in 0..32 {
        for x in 0..16 {
            assert_eq!((got[phase * 16 + x][3] * 255.0).round() as usize, phase,
                       "alpha order phase {phase} pixel {x}");
        }
    }
    println!("PASS: 32 distinct write/read alternations preserve alpha order");
    // Write through a same-format view and then a view of that view. Both planes
    // must alias the parent's corresponding subresource, not an independent image.
    {
        let view = texture.new_texture_view(PixelFormat::RGB10A82PXR10,
            TextureType::Type2D, 0..1, 0..1, Some(2)).expect("XR10 view");
        let nested = view.new_texture_view(PixelFormat::RGB10A82PXR10,
            TextureType::Type2D, 0..1, 0..1, Some(3)).expect("nested XR10 view");
        for (which, target) in [(&view, 0u32), (&nested, 1u32)] {
            let mut changed = values;
            for (i, value) in changed.iter_mut().enumerate() {
                value.swap(0, 2);
                value[3] = ((i as u32 * 13 + target * 31) % 256) as f32 / 255.0;
            }
            // SAFETY: all preceding commands completed; the Shared buffer holds 16 float4s.
            unsafe { input.contents().unwrap().cast::<[f32; 4]>().as_ptr()
                .copy_from_nonoverlapping(changed.as_ptr(), 16); }
            dispatch(d, &write, which, &input, [16, 1, 1], 1);
            dispatch(d, &read, &texture, &output, [16, 1, 1], 1);
            let mut bytes = [0u8; 64];
            texture.get_bytes(&mut bytes, 64, 64,
                Region { origin: [0; 3], size: [16, 1, 1] }, 0, 0).expect("parent RGB bytes");
            // SAFETY: the parent read completed and fills the Shared output buffer.
            let got = unsafe { std::slice::from_raw_parts(output.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 16) };
            for i in 0..16 {
                let c = changed[i].map(|v| code(v, false));
                let word = u32::from_le_bytes(bytes[i * 4..i * 4 + 4].try_into().unwrap());
                assert_eq!(word, c[0] << 20 | c[1] << 10 | c[2], "view {target} RGB pixel {i}");
                assert_eq!((got[i][3] * 255.0).round() as u32, code(changed[i][3], true),
                           "view {target} alpha pixel {i}");
            }
        }
        // SAFETY: all commands completed before restoring input for the next checks.
        unsafe { input.contents().unwrap().cast::<[f32; 4]>().as_ptr()
            .copy_from_nonoverlapping(values.as_ptr(), 16); }
    }
    println!("PASS: XR10 view and nested-view writes alias both parent planes");
    // The real compositor binds access::read_write. Its storage load must decode
    // RGB and load all eight alpha bits, including a zero texel outside either axis.
    dispatch(d, &write, &texture, &input, [16, 1, 1], 1);
    let read_write = pipeline(d, lib, "xr10_read_write");
    dispatch(d, &read_write, &texture, &ordered, [32, 2, 1], 1);
    // SAFETY: the completed 32x2 dispatch filled 64 float4 values of this buffer.
    let before = unsafe { std::slice::from_raw_parts(
        ordered.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 64) };
    let mut changed = [[0.0; 4]; 16];
    for i in 0..64 {
        if i >= 16 {
            assert_eq!(before[i], [0.0; 4], "storage read outside pixel {i}");
            continue;
        }
        let expected = [
            (code(values[i][0], false) as f32 - 384.0) / 510.0,
            (code(values[i][1], false) as f32 - 384.0) / 510.0,
            (code(values[i][2], false) as f32 - 384.0) / 510.0,
            code(values[i][3], true) as f32 / 255.0,
        ];
        for lane in 0..4 {
            assert!((before[i][lane] - expected[lane]).abs() < 2e-6,
                    "storage read pixel {i} lane {lane}: {:?} expected {:?}", before[i], expected);
        }
        changed[i] = [expected[2], expected[0] * 0.5, expected[1] + 0.25, 1.0 - expected[3]];
    }
    texture.get_bytes(&mut raw, 64, 64,
        Region { origin: [0; 3], size: [16, 1, 1] }, 0, 0).expect("read-modify-write RGB words");
    dispatch(d, &read, &texture, &output, [16, 1, 1], 1);
    // SAFETY: the sampled read completed and fills the Shared output buffer.
    let got = unsafe { std::slice::from_raw_parts(output.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 16) };
    for i in 0..16 {
        let c = changed[i].map(|v| code(v, false));
        let word = u32::from_le_bytes(raw[i * 4..i * 4 + 4].try_into().unwrap());
        assert_eq!(word, c[0] << 20 | c[1] << 10 | c[2], "read-modify-write RGB pixel {i}");
        assert_eq!((got[i][3] * 255.0).round() as u32, code(changed[i][3], true),
                   "read-modify-write alpha pixel {i}");
    }
    println!("PASS: XR10 storage reads decode RGB+alpha, zero OOB, and preserve read-modify-write results");
    // Each dispatch must see the preceding dispatch's alpha storage write. Starting
    // at zero gives 32 distinct predecessor values, rather than an alternating pair.
    let step = pipeline(d, lib, "xr10_read_write_alpha_step");
    let q = d.new_command_queue(1).expect("read-write queue");
    let c = q.command_buffer().expect("read-write commands");
    let mut e = c.compute_command_encoder(DispatchType::Serial).expect("read-write encoder");
    e.set_texture(Some(&texture), 0).expect("read-write texture");
    e.set_compute_pipeline_state(&phase_write).expect("zero alpha pipeline");
    e.set_buffer(Some(&input), 0, 0).expect("zero alpha input");
    e.set_bytes(&0u32.to_le_bytes(), 1).expect("zero alpha");
    e.dispatch_threads([16, 1, 1], [8, 1, 1]).expect("zero alpha dispatch");
    e.set_compute_pipeline_state(&step).expect("alpha step pipeline");
    for phase in 0..32u64 {
        e.set_buffer(Some(&ordered), phase * 256, 0).expect("alpha step output");
        e.dispatch_threads([16, 1, 1], [8, 1, 1]).expect("alpha step dispatch");
    }
    e.end_encoding();
    c.commit().expect("alpha step commit");
    c.wait_until_completed().expect("alpha step completion");
    assert!(c.error().is_none(), "{:?}", c.error());
    // SAFETY: all 32 storage read-modify-write dispatches completed.
    let got = unsafe { std::slice::from_raw_parts(
        ordered.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 512) };
    for phase in 0..32 {
        for x in 0..16 {
            assert_eq!((got[phase * 16 + x][3] * 255.0).round() as usize, phase,
                       "storage read-write alpha order phase {phase} pixel {x}");
        }
    }
    println!("PASS: 32 storage read-modify-write dispatches observe distinct alpha predecessors");
    // The same generic shader must retain a direct float texture's values, including
    // NaNs and infinities. Only the XR10 format word may enter the conversion arm.
    {
        let mut plain = desc;
        plain.pixel_format = PixelFormat::RGBA32Float;
        let plain = d.new_texture(&plain, Some(2)).expect("plain float texture");
        dispatch(d, &write, &plain, &input, [16, 1, 1], 1);
        let mut bytes = [0u8; 256];
        plain.get_bytes(&mut bytes, 256, 256,
            Region { origin: [0; 3], size: [16, 1, 1] }, 0, 0).expect("plain float bytes");
        for i in 0..16 {
            for lane in 0..4 {
                let at = i * 16 + lane * 4;
                let actual = u32::from_le_bytes(bytes[at..at + 4].try_into().unwrap());
                assert_eq!(actual, values[i][lane].to_bits(), "plain float pixel {i} lane {lane}");
            }
        }
        dispatch(d, &read_write, &plain, &ordered, [32, 2, 1], 1);
        // SAFETY: the direct-format storage read completed and captured 64 float4s.
        let before = unsafe { std::slice::from_raw_parts(
            ordered.contents().unwrap().cast::<[f32; 4]>().as_ptr(), 64) };
        for i in 0..16 {
            for lane in 0..4 {
                assert_eq!(before[i][lane].to_bits(), values[i][lane].to_bits(),
                           "plain float storage read pixel {i} lane {lane}");
            }
        }
    }
    println!("PASS: generic RGBA32Float storage reads and writes preserve all source bits");
    let mut large = desc;
    large.width = 1920;
    large.height = 1080;
    large.storage_mode = StorageMode::Private;
    let large = d.new_texture(&large, Some(2)).expect("timing texture");
    dispatch(d, &write, &large, &input, [1920, 1080, 1], 1); // pipeline warmup
    let (gpu_ns, wall) = dispatch(d, &write, &large, &input, [1920, 1080, 1], 10);
    println!("TIMING: 1920x1080 two-plane store x10: GPU {:.3} ms/dispatch; commit+wait {:.3} ms total",
             gpu_ns as f64 / 1e7, wall * 1e3);
}

fn main() {
    let file = std::env::args().nth(1).expect("usage: idroid-xr10-storage-check check.metallib");
    let lib = Library::from_metallib(&std::fs::read(file).expect("read metallib")).expect("library");
    let instance = Instance::new(&[]).expect("Vulkan instance");
    let physical = instance.physical_devices().expect("physical devices");
    assert!(!physical.is_empty(), "no Vulkan device");
    for p in physical {
        let d = Device::new(&p, DeviceOptions::default()).expect("runtime floor");
        check(&d, &lib);
    }
}
