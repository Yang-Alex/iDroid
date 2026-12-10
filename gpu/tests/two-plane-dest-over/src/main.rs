//! Owned exact PF550 destination-over / same-draw overlap; no firmware or user data.
use metal2vulkan::metal::{BlendFactor, ColorWriteMask};
use metal2vulkan_runtime::*;
struct Reader<'a> {
    data: &'a [u8],
    at: usize,
}
impl<'a> Reader<'a> {
    fn bytes(&mut self, n: usize) -> &'a [u8] {
        let end = self.at.checked_add(n).expect("bounded fixture");
        let out = self.data.get(self.at..end).expect("complete fixture");
        self.at = end;
        out
    }
    fn u32(&mut self) -> u32 {
        u32::from_le_bytes(self.bytes(4).try_into().expect("u32"))
    }
    fn f32(&mut self) -> f32 {
        f32::from_bits(self.u32())
    }
}
struct Case {
    clear_index: u32,
    sequence: u32,
    triangles: u32,
    counter: u32,
    clear: f32,
    alphas: [f32; 4],
    expected: Vec<u8>,
}
fn source(lib: &Library, name: &str) -> StageSource {
    StageSource::Function(FunctionDescriptor::new(lib.function(name).expect("entry")))
}
fn mapped(buffer: &Buffer, len: usize) -> &[u8] {
    // SAFETY: every caller waits for GPU completion before reading these Shared bytes.
    unsafe { std::slice::from_raw_parts(buffer.contents().expect("Shared mapping").as_ptr(), len) }
}
fn main() {
    let args: Vec<_> = std::env::args().collect();
    assert!(
        args.len() == 3 || args.len() == 4,
        "CHECK.METALLIB METAL_REFERENCE.BIN [NEW_SCRATCH_OUTPUT_DIR]"
    );
    let output = args.get(3).map(std::path::PathBuf::from);
    if let Some(path) = &output {
        std::fs::create_dir(path).expect(
            "caller-provided NEW scratch output directory; existing paths never overwritten",
        );
    }
    let raw = std::fs::read(&args[2]).expect("Metal reference");
    assert!(raw.len() < 1024 * 1024);
    let mut r = Reader { data: &raw, at: 0 };
    assert_eq!(r.bytes(8), b"TPDOREF1");
    let (w, h, rgb, rp, alpha, ap, len, count) = (
        r.u32(),
        r.u32(),
        r.u32(),
        r.u32(),
        r.u32(),
        r.u32(),
        r.u32(),
        r.u32(),
    );
    assert_eq!(
        (w, h, rgb, rp, alpha, ap, len, count),
        (8, 4, 256, 64, 4096, 64, 8192, 48)
    );
    let mut cases = Vec::new();
    for _ in 0..count {
        let (clear_index, sequence, triangles, counter) = (r.u32(), r.u32(), r.u32(), r.u32());
        let clear = r.f32();
        let alphas = [r.f32(), r.f32(), r.f32(), r.f32()];
        assert!(triangles == 1 || triangles == 4);
        assert_eq!(counter, w * h * triangles);
        cases.push(Case {
            clear_index,
            sequence,
            triangles,
            counter,
            clear,
            alphas,
            expected: r.bytes(len as usize).to_vec(),
        });
    }
    assert_eq!(r.at, raw.len(), "no trailing stale fixture");
    let lib =
        Library::from_metallib(&std::fs::read(&args[1]).expect("owned library")).expect("library");
    let instance = Instance::new(&[]).expect("instance");
    let mut devices = 0;
    let mut failures = 0;
    for physical in instance.physical_devices().expect("physical devices") {
        devices += 1;
        let d = Device::new(&physical, DeviceOptions::default()).expect("device");
        let enabled_roaa =
            d.translator().profile().enabled().features.contains(
                &metal2vulkan::device::VkFeature::RasterizationOrderColorAttachmentAccess,
            );
        println!(
            "runtime_enabled_roaa={} actual_enabled_extensions={:?}",
            enabled_roaa,
            d.extensions()
        );
        assert!(
            enabled_roaa,
            "runtime device creation must enable real raster-order color attachment access"
        );
        let _indices = d
            .grant_indices(IndexClass::Texture, 1, 3)
            .expect("texture indices");
        let target_block = d
            .take_block(MemoryClass::Shared, 65536)
            .expect("target block");
        let backing = d
            .new_buffer(target_block.id, 0, 65536, Some(0))
            .expect("target backing");
        let counter_block = d
            .take_block(MemoryClass::Shared, 65536)
            .expect("independent counter block");
        let counter = d
            .new_buffer(counter_block.id, 0, 256, Some(0))
            .expect("counter");
        let params_block = d
            .take_block(MemoryClass::Shared, 65536)
            .expect("independent params block");
        let params = d
            .new_buffer(params_block.id, 0, 256, Some(0))
            .expect("params");
        // SAFETY: the resources are idle before texture creation and before any submission.
        unsafe {
            backing
                .contents()
                .expect("map")
                .as_ptr()
                .write_bytes(0xa5, 65536);
            counter
                .contents()
                .expect("map")
                .as_ptr()
                .write_bytes(0xa5, 256);
        }
        let mut td = TextureDescriptor::new(TextureType::Type2D, PixelFormat::RGB10A82PXR10, w, h);
        td.usage = TextureUsage::RENDER_TARGET | TextureUsage::SHADER_READ;
        let target = backing
            .new_ycbcr_texture(
                &td,
                Some(1),
                [
                    (u64::from(rgb), u64::from(rp)),
                    (u64::from(alpha), u64::from(ap)),
                ],
                (YCbCrRange::Full, YCbCrMatrix::Bt601),
            )
            .expect("real RGB10 and R8 alpha planes");
        td.pixel_format = PixelFormat::RGBA16Float;
        td.storage_mode = StorageMode::Private;
        let extra = d.new_texture(&td, Some(2)).expect("logical115");
        td.pixel_format = PixelFormat::R32Float;
        let extra2 = d.new_texture(&td, Some(3)).expect("logical55");
        let mut pd = RenderPipelineDescriptor::new(source(&lib, "cover"));
        pd.fragment = Some(source(&lib, "dest_over"));
        let mut c0 = ColorAttachmentDescriptor::new(PixelFormat::RGB10A82PXR10);
        c0.blending_enabled = true;
        c0.source_rgb_blend_factor = BlendFactor::OneMinusDestinationAlpha;
        c0.destination_rgb_blend_factor = BlendFactor::One;
        c0.source_alpha_blend_factor = BlendFactor::OneMinusDestinationAlpha;
        c0.destination_alpha_blend_factor = BlendFactor::One;
        pd.color_attachments[0] = Some(c0);
        for (i, pf) in [(1, PixelFormat::RGBA16Float), (2, PixelFormat::R32Float)] {
            let mut c = ColorAttachmentDescriptor::new(pf);
            c.write_mask = ColorWriteMask::NONE;
            pd.color_attachments[i] = Some(c);
        }
        let state = d
            .new_render_pipeline_state(&pd, |s| {
                assert!(s.is_empty());
                Ok(vec![])
            })
            .expect("actual550/115/55 maskf/0/0, alpha physical3");
        println!(
            "static_pipeline_precision_notes={:?}",
            state.precision_notes()
        );
        let q = d.new_command_queue(1).expect("queue");
        for c in &cases {
            // SAFETY: the preceding case's completion wait finished all GPU work before these CPU writes.
            unsafe {
                backing
                    .contents()
                    .expect("map")
                    .as_ptr()
                    .write_bytes(0xa5, 65536);
                counter
                    .contents()
                    .expect("map")
                    .as_ptr()
                    .write_bytes(0xa5, 256);
                counter
                    .contents()
                    .expect("map")
                    .as_ptr()
                    .cast::<u32>()
                    .write(0);
                params
                    .contents()
                    .expect("map")
                    .as_ptr()
                    .copy_from_nonoverlapping(c.alphas.as_ptr().cast::<u8>(), 16);
            }
            let mut pass = RenderPassDescriptor::default();
            for (i, t) in [&target, &extra, &extra2].into_iter().enumerate() {
                pass.color_attachments[i].texture = Some(t.clone());
                pass.color_attachments[i].load_action = LoadAction::Clear;
                pass.color_attachments[i].store_action = StoreAction::Store;
                pass.color_attachments[i].clear_color = if i == 0 {
                    ClearColor::new(0., 0., 0., f64::from(c.clear))
                } else {
                    ClearColor::new(0.25, 0.25, 0.25, 0.25)
                };
            }
            let cb = q.command_buffer().expect("command");
            let mut e = cb.render_command_encoder(&pass).expect("render encoder");
            e.set_render_pipeline_state(&state).expect("state");
            e.set_fragment_buffer(Some(&params), 0, 0).expect("alphas");
            e.set_fragment_buffer(Some(&counter), 0, 1)
                .expect("counter");
            e.draw_primitives(PrimitiveType::Triangle, 0, c.triangles * 3, 1, 0)
                .expect("one draw with overlapping primitives");
            e.end_encoding();
            cb.commit().expect("commit");
            cb.wait_until_completed().expect("complete");
            assert!(cb.error().is_none(), "{:?}", cb.error());
            let actual = mapped(&backing, len as usize);
            let mut rgb_bad = 0;
            let mut alpha_bad = 0;
            let mut padding_bad = 0;
            let mut max_rgb = 0;
            let mut max_alpha = 0;
            for y in 0..h {
                for x in 0..w {
                    let at = (rgb + y * rp + x * 4) as usize;
                    let a = u32::from_le_bytes(actual[at..at + 4].try_into().expect("RGB"));
                    let b = u32::from_le_bytes(
                        c.expected[at..at + 4].try_into().expect("referenceRGB"),
                    );
                    for shift in [0, 10, 20] {
                        let delta = ((a >> shift) & 1023).abs_diff((b >> shift) & 1023);
                        max_rgb = max_rgb.max(delta);
                        rgb_bad += u32::from(delta > 1);
                    }
                    let at = (alpha + y * ap + x) as usize;
                    let delta = actual[at].abs_diff(c.expected[at]);
                    max_alpha = max_alpha.max(delta);
                    alpha_bad += u32::from(delta != 0);
                }
            }
            for at in 0..len {
                let rgb_pixel = at >= rgb && at < rgb + rp * h && (at - rgb) % rp < w * 4;
                let alpha_pixel = at >= alpha && at < alpha + ap * h && (at - alpha) % ap < w;
                if !rgb_pixel && !alpha_pixel {
                    padding_bad += u32::from(actual[at as usize] != c.expected[at as usize]);
                }
            }
            let cbits = mapped(&counter, 256);
            let n = u32::from_le_bytes(cbits[..4].try_into().expect("counter"));
            let guards = cbits[4..].iter().filter(|&&b| b != 0xa5).count();
            if let Some(dir) = &output {
                use std::io::Write;
                let prefix = format!(
                    "device{}-clear{}-seq{}-tris{}",
                    devices, c.clear_index, c.sequence, c.triangles
                );
                for (suffix, data) in [
                    ("actual.bin", actual),
                    ("counter.bin", cbits),
                    ("params.bin", mapped(&params, 16)),
                ] {
                    let path = dir.join(format!("{prefix}-{suffix}"));
                    let mut file = std::fs::OpenOptions::new()
                        .write(true)
                        .create_new(true)
                        .open(path)
                        .expect("new owned raw fixture output");
                    file.write_all(data).expect("complete raw fixture output");
                }
            }
            println!(
                "case clear{} seq{} tris{} counter{}/{} rgb_bad{} max_rgb_code{} alpha_bad{} max_alpha_byte{} padding_bad{} counter_guard{} first_rgb{:08x} alpha{}/{}",
                c.clear_index,
                c.sequence,
                c.triangles,
                n,
                c.counter,
                rgb_bad,
                max_rgb,
                alpha_bad,
                max_alpha,
                padding_bad,
                guards,
                u32::from_le_bytes(
                    actual[rgb as usize..rgb as usize + 4]
                        .try_into()
                        .expect("RGB")
                ),
                actual[alpha as usize],
                c.expected[alpha as usize]
            );
            if rgb_bad != 0 || alpha_bad != 0 || padding_bad != 0 || n != c.counter || guards != 0 {
                failures += 1;
            }
        }
    }
    assert!(devices > 0, "actual GPU required");
    assert_eq!(
        failures, 0,
        "RGB must stay within1code, alpha/padding/atomic exact; report mismatches rather than widening thresholds"
    );
    println!(
        "PASS: realPF550 48Metalreferencecases, actualalphaSlot3, same-draw overlap/independentatomic and padding"
    );
}
