# Patches from LibreELEC

Taken from LibreELEC.tv commit `2948b1e945307882577370779950a74e0378d9da`
(master, 2026-12-08), `projects/Amlogic/patches/linux/`, where they apply to
Linux 7.3.4. Here they apply to 7.3.8 unchanged except where noted.
`kernel/build.sh` applies them after the pmaports patches and before
`kernel/patches`.

The point is the stateless video decoder **amvdec** (`drivers/media/platform/amlogic/amvdec`,
`CONFIG_VIDEO_MESON_AMVDEC`, module `meson-amvdec`): H.264, HEVC, VP9, MPEG-2
and VC-1 through the V4L2 request API. It replaces the staging meson-vdec
and binds the same DT node (`amlogic,gxl-vdec` in `meson-gxl.dtsi`).

| Patch | Why |
| --- | --- |
| amlogic-0001 set meson-gx cma pool to 384MB | The decoder's frames come from CMA; LibreELEC enlarges the pool for it (4K HEVC/VP9 want 16-24 reference frames of ~12 MB) |
| amlogic-0172 drm/meson: overlay: fix the Amlogic FBC memory saving mode check | Display-side fix for decoder frames in Amlogic FBC layouts (0191 exports them) |
| amlogic-0174 media: videobuf2: dma-contig: fix cache maintenance of non-coherent buffers | Decoder frames mapped through dma-buf were read with stale cache lines |
| amlogic-0175 staging: media: meson: vdec: remove the driver | The old stateful driver claims the same DT node |
| amlogic-0176 .. 0180 media: uapi/v4l2-ctrls/Documentation | Pixel formats and controls the decoder uses (AM21B/AM21C, VC-1, MPEG-4 Part 2/H.263 stateless) |
| amlogic-0181 media: amlogic: add the video decoder core | The driver |
| amlogic-0182, 0183 (+ fixups 0184, 0185), 0186, 0187 | MPEG-2, H.264, HEVC, VP9 |
| amlogic-0189, 0190 dt-bindings: media: amlogic,gx-vdec | Binding text only (maintainers; VP9 not on GXBB) |
| amlogic-0191 media: amlogic: amvdec: export HEVC basic-layout compressed frames | Part of the series; later patches build on it |
| amlogic-0266 media: amlogic: amvdec: add VC-1 decoding | **Rebased**: LibreELEC applies it after 0264 (S4 support), which is not taken; only the Makefile line and the `MODULE_FIRMWARE()` line moved |

Not taken from the series: 0188 (arm64 defconfig; this port uses pmaports'
config), 0192 (4K HEVC on GXBB only), 0263-0265 and 0267 (S4, AV1 on S4).

Not needed or not wanted from the rest of the directory: the mmc meson-gx busy
timeout fixes 0130-0133 are already in 7.3.8 (0131-0133 exactly, 0130 in a
backported form); 0125 (meson_gxbb_wdt suspend) and 0134 (meson-gpio
`IRQCHIP_SKIP_SET_WAKE`) overlap this port's own 0006 and 0009; 0141/0143 (p212
SDIO at 100 MHz/UHS) are WIP and would change the Wi-Fi link, untested here;
panfrost, the HDMI 2.0 scrambling and dw-hdmi rework, deep colour, S/PDIF
audio, S4 and other boards' patches do not concern this board.

Firmware (not in the kernel): for GXL the driver loads
`meson/vdec/gxl_h264_multi.bin`, `meson/vdec/gxl_hevc.bin`,
`meson/vdec/gxl_vp9.bin`, `meson/vdec/gxl_mpeg12_multi.bin` and
`amrisc/amrisc_vc1.bin`. `gxl_hevc.bin` and `gxl_vp9.bin` are the same files as
in linux-firmware; the other three are only in
<https://github.com/LibreELEC/meson-firmware> (commit `d77a42f`, the one
LibreELEC packages).
