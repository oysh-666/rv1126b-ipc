# Third-Party Notices

The MIT license in [`LICENSE`](LICENSE) applies to the original source code of
this project. The repository also contains third-party libraries and vendor
components under their own licenses. License texts that could be obtained for
the vendored component are kept next to the component; the table below is a
summary, not a replacement for those texts.

## Vendored under `app/third_party/`

| Component | License | Location |
|---|---|---|
| GStreamer 1.24.13 / GLib 2.76.x | LGPL-2.1-or-later | `gst-sysroot/`, `gst-runtime/` (see `COPYING.GStreamer`, `COPYING.GLib`) |
| GStreamer runtime plugins | each plugin's upstream license | `gst-runtime/gstreamer-1.0/` |
| Rockchip MPP | Apache-2.0 / MIT | `rockchip_mpp/` (see `LICENSES/`) |
| Rockchip RKAIQ | Apache-2.0 | `rockchip_rkaiq/` (see `LICENSE`) |
| Rockchip RGA | Apache-2.0 | `rockchip_rga/` (see `COPYING`) |
| FFmpeg 6.1.3 | LGPL-2.1-or-later (GPL components disabled) | `ffmpeg/` (see `COPYING.LGPLv2.1`) |
| curl (libcurl) 8.7.1 | curl license | `curl/`, `curl-host/` |
| bzip2 | BSD-style | `bzip2/` |
| Opus | BSD | `opus/` (see `COPYING`) |
| ALSA libasound | LGPL-2.1-or-later | `alsa/` (see `COPYING`) |
| OpenSSL 3.2.1 | Apache-2.0 | `openssl/` (see `LICENSE.txt`) |
| SpeexDSP 1.2.1 | BSD-3-Clause | `speexdsp/` (see `COPYING`) |
| cJSON | MIT | `cjson/` (see `LICENSE`) |
| bsdiff / bspatch | BSD-2-Clause | `bsdiff/` |
| Rockchip motion detection `libmd_share.so` | BSD-3-Clause | `rockchip_md/` (see `LICENSE`) |
| Rockchip RKNN Runtime `librknnrt.so` | Rockchip Copyright Statement | `rockchip_rknn/` (see `LICENSE`; confirm redistribution with Rockchip) |

The complete per-component table and source notes are in
[`app/third_party/README.md`](app/third_party/README.md).

## Not distributed

- The YOLOv8-derived RKNN model `app/models/best.rknn` is **not** part of the
  public repository. Ultralytics tooling and models may be subject to AGPL or
  other license obligations; generate/provide your own model under terms you
  can comply with. See [`app/models/README.md`](app/models/README.md).
- The ALIENTEK RV1126B SDK, Yocto source trees (`sources/`), `device/`, and
  `layers/meta-rockchip/` are external build inputs and are not distributed in
  this repository.

If you redistribute this repository or a firmware image built from it, verify
the license obligations of every component you include, and add any missing
license texts or source offers required by those licenses.
