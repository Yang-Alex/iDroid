//! Wide, padded render-target backing test; no firmware/app data access.
use metal2vulkan_runtime::*;
const WIDTH: u32 = 1170;
const HEIGHT: u32 = 2532;
const RGB: u64 = 256;
const PITCH: u64 = 4864;
const ALPHA: u64 = RGB + PITCH * HEIGHT as u64 + 4096;
const APITCH: u64 = 1280;
fn source(lib: &Library, name: &str) -> StageSource {
    StageSource::Function(FunctionDescriptor::new(
        lib.function(name).expect("function"),
    ))
}
fn pipeline(d: &Device, lib: &Library, pf: PixelFormat, name: &str) -> RenderPipelineState {
    let mut p = RenderPipelineDescriptor::new(source(lib, "cover"));
    p.fragment = Some(source(lib, name));
    for (i, pf) in [pf, PixelFormat::RGBA16Float, PixelFormat::R32Float]
        .into_iter()
        .enumerate()
    {
        p.color_attachments[i] = Some(ColorAttachmentDescriptor::new(pf));
    }
    d.new_render_pipeline_state(&p, |s| {
        assert!(s.is_empty(), "unexpected samplers");
        Ok(vec![])
    })
    .expect("render pipeline")
}
fn main() {
    let lib = Library::from_metallib(
        &std::fs::read(std::env::args().nth(1).expect("check.metallib")).expect("metallib"),
    )
    .expect("library");
    let instance = Instance::new(&[]).expect("instance");
    for physical in instance.physical_devices().expect("devices") {
        let d = Device::new(&physical, DeviceOptions::default()).expect("device");
        let _ids = d.grant_indices(IndexClass::Texture, 1, 3).expect("indices");
        let length = ALPHA + APITCH * HEIGHT as u64 + 4096;
        let block = d
            .take_block(MemoryClass::Shared, length)
            .expect("Shared block");
        let bytes = d
            .new_buffer(block.id, 0, length, Some(0))
            .expect("backing buffer");
        for pf in [PixelFormat::RGB10A82PXR10, PixelFormat::BGR10XR] {
            // SAFETY: all previous work completed; this fills the idle backing buffer.
            unsafe {
                bytes
                    .contents()
                    .unwrap()
                    .as_ptr()
                    .write_bytes(0xa5, length as usize);
            }
            let mut desc = TextureDescriptor::new(TextureType::Type2D, pf, WIDTH, HEIGHT);
            desc.usage = TextureUsage::SHADER_READ | TextureUsage::RENDER_TARGET;
            let target = if pf == PixelFormat::RGB10A82PXR10 {
                bytes
                    .new_ycbcr_texture(
                        &desc,
                        Some(1),
                        [(RGB, PITCH), (ALPHA, APITCH)],
                        (YCbCrRange::Full, YCbCrMatrix::Bt601),
                    )
                    .expect("two real planes")
            } else {
                bytes
                    .new_texture(&desc, Some(1), RGB, PITCH)
                    .expect("single real plane")
            };
            desc.pixel_format = PixelFormat::RGBA16Float;
            desc.storage_mode = StorageMode::Private;
            let extra = d.new_texture(&desc, Some(2)).expect("MRT1");
            desc.pixel_format = PixelFormat::R32Float;
            let mask = d.new_texture(&desc, Some(3)).expect("MRT2");
            let first = pipeline(&d, &lib, pf, "initialize");
            let fetched = pipeline(&d, &lib, pf, "fetch_color");
            let q = d.new_command_queue(1).expect("queue");
            let command = q.command_buffer().expect("commands");
            let mut pass = RenderPassDescriptor::default();
            for (i, t) in [&target, &extra, &mask].into_iter().enumerate() {
                pass.color_attachments[i].texture = Some(t.clone());
                pass.color_attachments[i].load_action = LoadAction::Clear;
                pass.color_attachments[i].clear_color = ClearColor::new(0., 0., 0., 0.);
                pass.color_attachments[i].store_action = StoreAction::Store;
            }
            let mut e = command.render_command_encoder(&pass).expect("encoder");
            e.set_render_pipeline_state(&first)
                .expect("initial pipeline");
            e.draw_primitives(PrimitiveType::Triangle, 0, 3, 1, 0)
                .expect("full-width draw");
            e.set_render_pipeline_state(&fetched)
                .expect("fetch pipeline");
            for _ in 0..2 {
                e.draw_primitives(PrimitiveType::Triangle, 0, 3, 1, 0)
                    .expect("ordered full-width fetch");
            }
            e.end_encoding();
            command.commit().expect("commit");
            command.wait_until_completed().expect("completion");
            assert!(command.error().is_none(), "{:?}", command.error());
            // SAFETY: rendering and its copies into these Shared bytes completed.
            let actual = unsafe {
                std::slice::from_raw_parts(bytes.contents().unwrap().as_ptr(), length as usize)
            };
            let white = (894u32 << 20) | (894u32 << 10) | 894u32;
            for y in 0..HEIGHT as usize {
                for x in 0..WIDTH as usize {
                    let at = RGB as usize + y * PITCH as usize + x * 4;
                    let word = u32::from_le_bytes(actual[at..at + 4].try_into().unwrap());
                    assert_eq!(word & 0x3fffffff, white, "{pf:?} RGB x{x} y{y}");
                    if pf == PixelFormat::RGB10A82PXR10 {
                        let alpha = actual[ALPHA as usize + y * APITCH as usize + x];
                        assert_eq!(alpha, if x % 251 == 0 { 0 } else { 255 }, "alpha x{x} y{y}");
                    }
                }
                assert!(
                    actual[RGB as usize + y * PITCH as usize + WIDTH as usize * 4
                        ..RGB as usize + (y + 1) * PITCH as usize]
                        .iter()
                        .all(|&x| x == 0xa5),
                    "RGB row padding"
                );
                if pf == PixelFormat::RGB10A82PXR10 {
                    assert!(
                        actual[ALPHA as usize + y * APITCH as usize + WIDTH as usize
                            ..ALPHA as usize + (y + 1) * APITCH as usize]
                            .iter()
                            .all(|&x| x == 0xa5),
                        "alpha row padding"
                    );
                }
            }
            let rb_block = d
                .take_block(MemoryClass::Shared, 65536)
                .expect("readback block");
            let rb = d
                .new_buffer(rb_block.id, 0, 65536, Some(0))
                .expect("readback buffer");
            let copy = q.command_buffer().expect("readback commands");
            let mut blit = copy.blit_command_encoder().expect("readback blit");
            for (row, y) in [0, HEIGHT / 2, HEIGHT - 1].into_iter().enumerate() {
                let place = TexturePlace {
                    origin: [0, y, 0],
                    ..TexturePlace::default()
                };
                let offset = row as u64 * u64::from(WIDTH) * 12;
                blit.copy_from_texture_to_buffer(
                    &mask,
                    place,
                    [WIDTH, 1, 1],
                    &rb,
                    BufferLayout {
                        offset,
                        bytes_per_row: u64::from(WIDTH) * 4,
                        bytes_per_image: u64::from(WIDTH) * 4,
                    },
                )
                .expect("MRT2 private readback");
                blit.copy_from_texture_to_buffer(
                    &extra,
                    place,
                    [WIDTH, 1, 1],
                    &rb,
                    BufferLayout {
                        offset: offset + u64::from(WIDTH) * 4,
                        bytes_per_row: u64::from(WIDTH) * 8,
                        bytes_per_image: u64::from(WIDTH) * 8,
                    },
                )
                .expect("MRT1 private readback");
            }
            blit.end_encoding();
            copy.commit().expect("readback commit");
            copy.wait_until_completed().expect("readback completion");
            assert!(copy.error().is_none(), "{:?}", copy.error());
            // SAFETY: all private→Shared readback blits completed before examining the bytes.
            let readback =
                unsafe { std::slice::from_raw_parts(rb.contents().unwrap().as_ptr(), 65536) };
            for (row, y) in [0, HEIGHT / 2, HEIGHT - 1].into_iter().enumerate() {
                let offset = row * WIDTH as usize * 12;
                let masks = &readback[offset..offset + WIDTH as usize * 4];
                assert!(
                    masks
                        .chunks_exact(4)
                        .all(|x| f32::from_le_bytes(x.try_into().unwrap()) == 1.),
                    "MRT2 full row coverage"
                );
                let rgba = &readback[offset + WIDTH as usize * 4..offset + WIDTH as usize * 12];
                for pixel in rgba.chunks_exact(8) {
                    let values: Vec<_> = pixel
                        .chunks_exact(2)
                        .map(|x| u16::from_le_bytes(x.try_into().unwrap()))
                        .collect();
                    assert_eq!(values, [0x3400, 0x3800, 0x3a00, 0x3c00], "MRT1 row{y}");
                }
            }
            println!(
                "PASS: {pf:?}1170x2532 padded backing, all RGB/alpha pixels, two ordered fetches, MRT115/55 first/middle/last rows and row padding"
            );
        }
    }
}
