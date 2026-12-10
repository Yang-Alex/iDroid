//! Exact authored 554/115/55 masked-color regression, no firmware/app-data access.
use metal2vulkan_runtime::*;
use metal2vulkan::metal::{BlendFactor, ColorWriteMask};
const PITCH: u64 = 256;
const OFFSETS: [u64; 3] = [256, 4096, 8192];
const COUNTER: u64 = 12288;
fn source(lib: &Library, name: &str) -> StageSource {
    StageSource::Function(FunctionDescriptor::new(lib.function(name).expect("entry")))
}
fn main() {
    let lib = Library::from_metallib(
        &std::fs::read(std::env::args().nth(1).expect("owned fixture metallib"))
            .expect("fixture bytes"),
    )
    .expect("library");
    let mode = std::env::args().nth(2);
    assert!(mode.is_none() || matches!(mode.as_deref(), Some("--separate-counter" | "--shared-alias")), "optional modes --shared-alias or legacy --separate-counter only");
    // Match the measured Metal reference by default. Shared storage-buffer/image aliasing is
    // a separate explicit regression for the repaired bounded-window write-back case.
    let separate_counter = mode.as_deref() != Some("--shared-alias");
    let instance = Instance::new(&[]).expect("instance");
    let mut devices = 0;
    for physical in instance.physical_devices().expect("physical devices") {
        devices += 1;
        let d = Device::new(&physical, DeviceOptions::default()).expect("device");
        let _indices = d
            .grant_indices(IndexClass::Texture, 1, 3)
            .expect("texture indices");
        let block = d.take_block(MemoryClass::Shared, 65536).expect("block");
        let bytes = d.new_buffer(block.id, 0, 65536, Some(0)).expect("buffer");
        // SAFETY: the buffer is idle and no submission has used it.
        let initial = unsafe {
            std::slice::from_raw_parts_mut(bytes.contents().expect("mapped").as_ptr(), 65536)
        };
        initial.fill(0xa5);
        for (i, size) in [16usize, 32, 16].into_iter().enumerate() {
            for y in 0..4 {
                initial[OFFSETS[i] as usize + y * PITCH as usize
                    ..OFFSETS[i] as usize + y * PITCH as usize + size]
                    .fill(0x31 + i as u8);
            }
        }
        initial[COUNTER as usize..COUNTER as usize + 4].fill(0);
        let counter_block = if separate_counter { Some(d.take_block(MemoryClass::Shared,65536).expect("separate counter block")) } else { None };
        let counter = if let Some(block) = &counter_block { d.new_buffer(block.id,0,256,Some(0)).expect("separate counter buffer") } else { bytes.clone() };
        let counter_offset = if separate_counter { 0 } else { COUNTER };
        if separate_counter {
            // SAFETY: the separate Shared counter is idle before any submission.
            let c = unsafe { std::slice::from_raw_parts_mut(counter.contents().expect("mapped counter").as_ptr(),256) };
            c.fill(0xa5); c[..4].fill(0);
        }
        let mut textures = Vec::new();
        let mut p = RenderPipelineDescriptor::new(source(&lib, "masked_vertex"));
        p.fragment = Some(source(&lib, "masked_fragment"));
        for (i, pf) in [
            PixelFormat::BGR10XR,
            PixelFormat::RGBA16Float,
            PixelFormat::R32Float,
        ]
        .into_iter()
        .enumerate()
        {
            let mut td = TextureDescriptor::new(TextureType::Type2D, pf, 4, 4);
            td.usage = TextureUsage::RENDER_TARGET;
            textures.push(
                bytes
                    .new_texture(&td, Some(i as u32 + 1), OFFSETS[i], PITCH)
                    .expect("real pitched texture"),
            );
            let mut c = ColorAttachmentDescriptor::new(pf);
            if i == 0 {
                c.blending_enabled = true;
                c.destination_rgb_blend_factor = BlendFactor::OneMinusSourceAlpha;
                c.destination_alpha_blend_factor = BlendFactor::OneMinusSourceAlpha;
            } else {
                c.write_mask = ColorWriteMask::NONE;
            }
            p.color_attachments[i] = Some(c);
        }
        let state = d
            .new_render_pipeline_state(&p, |s| {
                assert!(s.is_empty());
                Ok(vec![])
            })
            .expect("masked exact pipeline");
        let queue = d.new_command_queue(1).expect("queue");
        let cb = queue.command_buffer().expect("command");
        let mut pass = RenderPassDescriptor::default();
        for (i, t) in textures.iter().enumerate() {
            pass.color_attachments[i].texture = Some(t.clone());
            pass.color_attachments[i].load_action = LoadAction::Load;
            pass.color_attachments[i].store_action = StoreAction::Store;
        }
        let mut e = cb.render_command_encoder(&pass).expect("encoder");
        e.set_render_pipeline_state(&state).expect("state");
        e.set_fragment_buffer(Some(&counter), counter_offset, 0)
            .expect("counter");
        e.draw_primitives(PrimitiveType::Triangle, 0, 3, 1, 0)
            .expect("draw");
        e.end_encoding();
        cb.commit().expect("commit");
        cb.wait_until_completed().expect("complete");
        assert!(cb.error().is_none(), "{:?}", cb.error());
        // SAFETY: all GPU writes have completed before the host observes mapped Shared bytes.
        let actual = unsafe {
            std::slice::from_raw_parts(bytes.contents().expect("mapped").as_ptr(), 65536)
        };
        // SAFETY: this mapping is read only after the GPU completion wait.
        let counter_bytes = unsafe { std::slice::from_raw_parts(counter.contents().expect("counter mapping").as_ptr().add(counter_offset as usize),256) };
        let n = u32::from_le_bytes(counter_bytes[..4].try_into().expect("counter word"));
        let first_words: Vec<_> = OFFSETS.iter().map(|&at| u32::from_le_bytes(actual[at as usize..at as usize+4].try_into().expect("target word"))).collect();
        eprintln!("DIAG masked mode={} counter={} firstwords={:08x?} gpu_start={} gpu_end={}", if separate_counter { "separate-counter" } else { "original-shared-alias" }, n, first_words, cb.gpu_start_time(),cb.gpu_end_time());
        for (i, size) in [16usize, 32, 16].into_iter().enumerate() {
            for y in 0..4 {
                let row = &actual[OFFSETS[i] as usize + y * PITCH as usize
                    ..OFFSETS[i] as usize + (y + 1) * PITCH as usize];
                if i == 0 {
                    for pixel in row[..size].chunks_exact(4) {
                        let word = u32::from_le_bytes(pixel.try_into().expect("word"));
                        let reference = 0xec949a58u32;
                        for shift in [0, 10, 20] {
                            let v = (word >> shift) & 1023;
                            let r = (reference >> shift) & 1023;
                            assert!(
                                v.abs_diff(r) <= 1,
                                "Metal source-over codes actual{word:08x} expected{reference:08x}"
                            );
                        }
                    }
                } else {
                    assert!(
                        row[..size].iter().all(|&b| b == 0x31 + i as u8),
                        "masked attachment{i} unchanged"
                    );
                }
                assert!(row[size..].iter().all(|&b| b == 0xa5), "row padding{i}");
            }
        }
        assert_eq!(n, 16, "atomic side effect once per covered pixel");
        assert!(counter_bytes[4..].iter().all(|&b| b == 0xa5), "counter guards");
        assert!(
            actual[COUNTER as usize + 4..COUNTER as usize + 256]
                .iter()
                .all(|&b| b == 0xa5)
        );
        println!(
            "PASS: exact554/115/55 source-over;16 pixels within1XR10code of actualMetal;masked115/55sentinels+rowpadding unchanged;atomic16"
        );
    }
    assert!(devices > 0, "must exercise actual GPU");
}
