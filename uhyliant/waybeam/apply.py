#!/usr/bin/env python3
"""Adds our USB camera as its own second stream (uh_pip + uh_thermal), the zone window (uh_zone, owner 2026-12-10: the camera crops the chosen
ground from the sensor at full resolution into a window in the stream; both draw through uh_rgn), anti-flicker (uh_flicker) and picture settings (uh_picture) to the pinned Waybeam tree: copies the sources, hooks start/stop into the
Star6E pipeline and the build. Also our resilience preset «uhyliant» (owner, 2026-12-07: the 1 Hz stutter): intra
refresh at Waybeam's «balanced» wave (~0.5 s), no SVC-T (OSD-safe), and a GOP so long that a full frame comes only at
the start and when the station asks for one after a loss (/request/idr); 30 s is only a safety net. And a lower bitrate
floor (owner, 2026-12-09: «0,5 Мбіт/с» sent 1.0-1.2): 64 kbit/s instead of 1000 (the station goes down to
100, and «Захист від втрат» takes its share out of that), see include/uh_venc_floor.h. Every anchor must occur exactly once, else the build stops (the pinned Waybeam moved).

    apply.py <waybeam source dir>

A board may go without the zone or camera 2 (UH_WAYBEAM_WITHOUT=zone,camera2, uhyliant/boards/<board>.conf WITHOUT):
their start is left out, so no memory is taken and the API answers 404, which the station takes as «no such feature».
"""

import os
import shutil
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent

EDITS = [
    (
        "Makefile",
        "STAR6E_ONLY_SRC := src/star6e_output.c",
        "STAR6E_ONLY_SRC := src/uh_rgn.c src/uh_pip.c src/uh_pip_core.c src/uh_thermal.c src/uh_usbdev.c src/uh_usbkeep.c src/uh_mjpeg_core.c src/uh_usbctl.c src/uh_usbctl_core.c src/uh_zone.c src/uh_zone_core.c src/uh_track_core.c src/uh_flicker.c src/uh_flicker_core.c src/uh_picture.c src/uh_picture_core.c src/uh_fps.c src/uh_fps_core.c src/uh_rate.c src/uh_rate_core.c src/star6e_output.c",
    ),
    ("src/star6e_pipeline.c", '#include "debug_osd.h"\n', '#include "debug_osd.h"\n#include "uh_flicker.h"\n#include "uh_picture.h"\n#include "uh_pip.h"\n#include "uh_venc_floor.h"\n#include "uh_zone.h"\n'),
    (
        "src/star6e_pipeline.c",
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n',
        '\t\t\tfprintf(stderr, "WARNING: debug OSD requested but MI_RGN unavailable\\n");\n\t\t}\n\t}\n'
        "\t/* FPV Uhyliant: a USB camera as its own second stream (uh_pip, uh_thermal; never composed). */\n"
        "\tuh_pip_start();\n"
        "\t/* FPV Uhyliant: «Зона» — port1 crops the chosen ground from the sensor into a window in the stream. */\n"
        "\tuh_zone_start(state->image_width, state->image_height, state->active_precrop.w, state->active_precrop.h,\n"
        "\t\tstate->venc_channel, &state->stored_fps, state->debug_osd != NULL);\n"
        "\t/* FPV Uhyliant: AE anti-flicker at the mains frequency (50 Hz by default; the IMX335 bin has 60). */\n"
        "\tuh_flicker_start();\n"
        "\t/* FPV Uhyliant: picture settings from the station (brightness, contrast, saturation, 3DNR, WDR). */\n"
        "\tuh_picture_start();\n",
    ),
    (
        "src/venc_config.c",
        '\t\t{ "patrol",     "balanced", 0, 0, 4.0 },\n',
        '\t\t{ "patrol",     "balanced", 0, 0, 4.0 },\n'
        '\t\t{ "uhyliant",   "balanced", 0, 0, 30.0 },  /* FPV Uhyliant: intra refresh, IDR on request only */\n',
    ),
    (
        "src/venc_api.c",
        '"fpv, ltr, ltr:<1-255>";',
        '"fpv, ltr, ltr:<1-255>, uhyliant";',
    ),
    (
        # Lower bitrate floor (owner, 2026-12-09): Waybeam's 1000 kbit/s rail exists for its SVC-T pyramid, which our
        # preset «uhyliant» does not use; a SIM / Starlink link needs 0.5 Mbit/s and less. uh_venc_floor.h.
        "include/venc_config.h",
        "#define VENC_BITRATE_MIN_KBPS 1000\n",
        "/* FPV Uhyliant: 64 on our image, no SVC-T there (uh_venc_floor.h; published in\n"
        " * /usr/share/uhyliant/venc-min-kbps for the camera's agent). */\n"
        "#define VENC_BITRATE_MIN_KBPS 64\n",
    ),
    ("src/star6e_controls.c", '#include "venc_jpeg.h"\n', '#include "venc_jpeg.h"\n#include "uh_venc_floor.h"\n'),
    (
        # Should the SDK refuse a rate under the old floor live, run at the old floor and say so (/tmp/uhvenc-floor).
        "src/star6e_controls.c",
        "static int apply_bitrate(uint32_t kbps)\n{\n",
        "static int uh_apply_bitrate_once(uint32_t kbps);\n\n"
        "/* FPV Uhyliant: under Waybeam's old floor the SDK might refuse the rate: then the old floor (uh_venc_floor.h). */\n"
        "static int apply_bitrate(uint32_t kbps)\n{\n"
        "\tif (uh_apply_bitrate_once(kbps) == 0)\n\t\treturn 0;\n"
        "\tif (kbps >= UH_VENC_OLD_FLOOR_KBPS || uh_apply_bitrate_once(UH_VENC_OLD_FLOOR_KBPS) != 0)\n\t\treturn -1;\n"
        "\tuh_venc_floor_note(UH_VENC_OLD_FLOOR_KBPS);\n\treturn 0;\n}\n\n"
        "static int uh_apply_bitrate_once(uint32_t kbps)\n{\n",
    ),
    (
        # The same at start-up: a channel the SDK refused at a low rate is created again at the old floor.
        "src/star6e_pipeline.c",
        "\tret = MI_VENC_CreateChn(*chn, &attr);\n\tif (ret != 0) {\n",
        "\tret = MI_VENC_CreateChn(*chn, &attr);\n"
        "\tif (ret != 0 && bitrate < UH_VENC_OLD_FLOOR_KBPS) {\n"
        "\t\t/* FPV Uhyliant: the SDK refused a rate under Waybeam's old floor (uh_venc_floor.h). */\n"
        "\t\tret = star6e_pipeline_start_venc(width, height, UH_VENC_OLD_FLOOR_KBPS, framerate, gop, codec,\n"
        "\t\t\trc_mode, vcfg, chn);\n"
        "\t\tif (ret == 0)\n\t\t\tuh_venc_floor_note(UH_VENC_OLD_FLOOR_KBPS);\n"
        "\t\treturn ret;\n\t}\n"
        "\tif (ret != 0) {\n",
    ),
    (
        # Sound from the camera's microphone (owner, 2026-12-09: mandatory). Waybeam leaves libopus on its defaults
        # (≈50 kbit/s, the heaviest encoder); ours: ≈24 kbit/s, in-band FEC for a lossy link, light on the CPU.
        "src/audio_codec.c",
        "\t\taudio_codec_opus_teardown(opus);\n\t\treturn -1;\n\t}\n\treturn 0;\n}\n",
        "\t\taudio_codec_opus_teardown(opus);\n\t\treturn -1;\n\t}\n"
        "\t/* FPV Uhyliant: the microphone's sound for the station (~24 kbit/s, FEC, light on the CPU). */\n"
        "\t{\n"
        "\t\tint (*ctl)(void *, int, ...) = (int (*)(void *, int, ...))(uintptr_t)dlsym(opus->lib,\n"
        '\t\t\t"opus_encoder_ctl");\n'
        "\t\tif (ctl) {\n"
        "\t\t\tctl(opus->encoder, 4002 /* OPUS_SET_BITRATE */, (int32_t)24000);\n"
        "\t\t\tctl(opus->encoder, 4010 /* OPUS_SET_COMPLEXITY */, (int32_t)3);\n"
        "\t\t\tctl(opus->encoder, 4012 /* OPUS_SET_INBAND_FEC */, (int32_t)1);\n"
        "\t\t\tctl(opus->encoder, 4014 /* OPUS_SET_PACKET_LOSS_PERC */, (int32_t)10);\n"
        "\t\t\t/* DTX: no sound (no microphone, a quiet room) = a comfort-noise packet about every 400 ms instead\n"
        "\t\t\t * of 50 a second; real sound goes out again from its first 20 ms. */\n"
        "\t\t\tctl(opus->encoder, 4016 /* OPUS_SET_DTX */, (int32_t)1);\n"
        "\t\t}\n"
        "\t}\n"
        "\treturn 0;\n}\n",
    ),
    (
        # Silence costs (almost) nothing on the link (owner 2026-12-10: «вимикається сам і вмикається сам, якщо є
        # звук»). With DTX libopus returns 2 bytes or less for a frame that need not be sent; Waybeam would send it
        # anyway (a board without a microphone cost ≈19 kbit/s on a LAN, ≈43 over WireGuard). Such a frame is not
        # sent, its 20 ms still move the RTP time on (RFC 7587); the sequence stays unbroken: the station sees no loss.
        "src/star6e_audio.c",
        "\t\t\t\tif (!state->stream_disabled)\n"
        "\t\t\t\t\t(void)star6e_audio_output_send(&state->output,\n"
        "\t\t\t\t\t\tenc_buf, (size_t)encoded,\n",
        "\t\t\t\tif (encoded <= 2) {\n"
        "\t\t\t\t\t/* FPV Uhyliant: an Opus DTX frame, nothing to send (its time still passes). */\n"
        "\t\t\t\t\tstate->rtp.timestamp += state->rtp_frame_ticks;\n"
        "\t\t\t\t} else if (!state->stream_disabled)\n"
        "\t\t\t\t\t(void)star6e_audio_output_send(&state->output,\n"
        "\t\t\t\t\t\tenc_buf, (size_t)encoded,\n",
    ),
    (
        "src/star6e_pipeline.c",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n",
        "\tstar6e_luma_tap_stop(state->luma_tap);\n\n"
        "\t/* FPV Uhyliant: the zone and the USB stream off (port1, port0's crop, the overlay, ROI) before the\n"
        "\t * VPE ports go. */\n"
        "\tuh_zone_stop();\n"
        "\tuh_pip_stop();\n"
        "\tuh_flicker_stop();\n"
        "\tuh_picture_stop();\n",
    ),
    # The sensor's rate (real SSC30KQ 2026-12-10: 5 fps for minutes after a watchdog reboot, the API saying 30): Waybeam
    # started the sensor at the saved video0.fps and never changed it afterwards (a live video0.fps only thins the
    # frames VPE→VENC, Waybeam's own model takes the sensor at the mode's most). So the sensor always starts at the
    # mode's most; the frames a second come from the thinning alone. include/uh_fps_core.h.
    (
        "src/sensor_select.c",
        "\tuint32_t requested_fps = target_fps ? target_fps : 30;\n",
        "\t/* FPV Uhyliant: the sensor at the mode's most, whatever video0.fps was saved (the bind thins the frames to\n"
        "\t * it, as for a live change): a start at a low video0.fps left the sensor there for good (uh_fps_core.h). */\n"
        "\tuint32_t requested_fps = mode->maxFps ? mode->maxFps : (target_fps ? target_fps : 30);\n",
    ),
    ("src/star6e_pipeline.c", '#include "uh_venc_floor.h"\n', '#include "uh_venc_floor.h"\n#include "uh_fps.h"\n'),
    (
        "src/star6e_pipeline.c",
        "\tuh_picture_start();\n",
        "\tuh_picture_start();\n"
        "\t/* FPV Uhyliant: the sensor kept at its start rate, the intra-refresh wave sized to the delivered frames. */\n"
        "\tuh_fps_start((int)state->sensor.pad_id, state->sensor.fps, state->venc_channel, state->image_height, vcfg);\n",
    ),
    ("src/star6e_pipeline.c", "\tuh_picture_stop();\n", "\tuh_picture_stop();\n\tuh_fps_stop();\n"),
    # The thermal camera as its own stream (owner 2026-12-16, uh_thermal.h): it rides the video's output (socket and
    # destination), given to it once the output is up and taken away before the output goes; its encoder channel
    # comes from Waybeam's own helper (CBR H.265, as the dual recorder's ch1).
    ("src/star6e_pipeline.c", '#include "uh_fps.h"\n', '#include "uh_fps.h"\n#include "uh_thermal.h"\n'),
    (
        "src/star6e_pipeline.c",
        "\t\tstar6e_audio_init(&state->audio, vcfg, &state->output);\n\t}\n",
        "\t\tstar6e_audio_init(&state->audio, vcfg, &state->output);\n\t}\n"
        "\t/* FPV Uhyliant: the thermal camera's own stream goes on the video's socket (uh_thermal.h). */\n"
        "\tif (!star6e_output_is_shm(&state->output))\n"
        "\t\tuh_thermal_set_output(&state->output, (uint16_t)vcfg->outgoing.max_payload_size);\n",
    ),
    (
        "src/star6e_pipeline.c",
        "\tstar6e_audio_teardown(&state->audio);\n\tstar6e_output_teardown(&state->output);\n",
        "\tuh_thermal_set_output(NULL, 0); /* FPV Uhyliant: before the socket goes */\n"
        "\tstar6e_audio_teardown(&state->audio);\n\tstar6e_output_teardown(&state->output);\n",
    ),
    (
        "src/star6e_pipeline.c",
        "\tstate->dual = NULL;\n\tstar6e_vpe_port0_set(\"record\", false);\n}\n",
        "\tstate->dual = NULL;\n\tstar6e_vpe_port0_set(\"record\", false);\n}\n\n"
        "/* FPV Uhyliant: the thermal camera's own encoder channel (uh_thermal.c), fed by the CPU, no bind. */\n"
        "int uh_star6e_venc_start(uint32_t w, uint32_t h, uint32_t kbps, uint32_t fps, uint32_t gop, MI_VENC_CHN *chn)\n"
        "{\n\treturn star6e_pipeline_start_venc(w, h, kbps, fps, gop, PT_H265, 3 /* CBR */, NULL, chn);\n}\n\n"
        "void uh_star6e_venc_stop(MI_VENC_CHN chn)\n{\n\tstar6e_pipeline_stop_venc(chn);\n}\n",
    ),
    # The main video's bitrate collapse (bench 2.1.48 bug 1, uh_rate.h): every frame's size looked at; in a collapse a
    # QP ceiling lies on top of whatever qpDelta / qpBounds are set (the whole intent is always written, so a setting
    # changed meanwhile keeps the ceiling, and the ceiling never outlives its hold).
    ("src/star6e_runtime.c", '#include "star6e_runtime.h"\n', '#include "star6e_runtime.h"\n#include "uh_rate.h"\n'),
    (
        "src/star6e_runtime.c",
        "\t\tpipeline_common_rate_watch(&ctx->rate_watch, vcfg,\n\t\t\tframe_size, wb_monotonic_us());\n",
        "\t\tpipeline_common_rate_watch(&ctx->rate_watch, vcfg,\n\t\t\tframe_size, wb_monotonic_us());\n"
        "\t\tuh_rate_watch(ps->venc_channel, frame_size, vcfg->video0.bitrate, vcfg->video0.fps,\n"
        "\t\t\tps->output_enabled, wb_monotonic_us()); /* FPV Uhyliant */\n",
    ),
    ("src/star6e_controls.c", '#include "uh_venc_floor.h"\n', '#include "uh_venc_floor.h"\n#include "uh_rate.h"\n'),
    (
        "src/star6e_controls.c",
        "static int rc_commit_intent(int require_bounds)\n{\n",
        "static volatile uint32_t g_uh_qp_cap; /* FPV Uhyliant: uh_rate.h, 0 = none */\n\n"
        "static int rc_commit_intent(int require_bounds)\n{\n",
    ),
    (
        "src/star6e_controls.c",
        "\t\t\t\t\t   : g_qp_defaults.max_qp;\n",
        "\t\t\t\t\t   : g_qp_defaults.max_qp;\n"
        "\t\tif (g_uh_qp_cap && *pmax > g_uh_qp_cap)\n"
        "\t\t\t*pmax = g_uh_qp_cap > *pmin ? g_uh_qp_cap : *pmin;\n",
    ),
    (
        "src/star6e_controls.c",
        "static int apply_qp_delta(int delta)\n{\n",
        "int uh_star6e_qp_cap(uint32_t max_qp)\n{\n\tg_uh_qp_cap = max_qp;\n\treturn rc_commit_intent(1);\n}\n\n"
        "static int apply_qp_delta(int delta)\n{\n",
    ),
]

# What starts each part a board may go without: this text is left out of EDITS.
STARTS = {
    "zone": "\tuh_zone_start(state->image_width, state->image_height, state->active_precrop.w, state->active_precrop.h,\n"
    "\t\tstate->venc_channel, &state->stored_fps, state->debug_osd != NULL);\n",
    "camera2": "\tuh_pip_start();\n",
}


def edits_without(parts):
    """EDITS with the start of the given parts left out; every other byte stays as it is."""
    edits = list(EDITS)
    for part in parts:
        if part not in STARTS:
            sys.exit(f"uh_pip: no such part to go without: {part}")
        places = [i for i, (_, _, new) in enumerate(edits) if STARTS[part] in new]
        if len(places) != 1:
            sys.exit(f"uh_pip: the start of {part} found {len(places)} times (need 1)")
        rel, old, new = edits[places[0]]
        edits[places[0]] = (rel, old, new.replace(STARTS[part], f"\t/* FPV Uhyliant: this board goes without {part}. */\n"))
    return edits


def main(argv):
    root = Path(argv[1])
    without = [x for x in os.environ.get("UH_WAYBEAM_WITHOUT", "").split(",") if x]
    for name in (
        "src/uh_rgn.c",
        "include/uh_rgn.h",
        "src/uh_zone.c",
        "src/uh_zone_core.c",
        "include/uh_zone.h",
        "include/uh_zone_core.h",
        "src/uh_track_core.c",
        "include/uh_track_core.h",
        "src/uh_pip.c",
        "src/uh_pip_core.c",
        "include/uh_pip.h",
        "include/uh_pip_core.h",
        "src/uh_thermal.c",
        "include/uh_thermal.h",
        "src/uh_usbdev.c",
        "include/uh_usbdev.h",
        "src/uh_usbkeep.c",
        "src/uh_uvchold.c",
        "include/uh_usbkeep.h",
        "src/uh_mjpeg_core.c",
        "include/uh_mjpeg_core.h",
        "src/uh_usbctl.c",
        "src/uh_usbctl_core.c",
        "include/uh_usbctl.h",
        "include/uh_usbctl_core.h",
        "src/uh_flicker.c",
        "src/uh_flicker_core.c",
        "include/uh_flicker.h",
        "include/uh_flicker_core.h",
        "src/uh_picture.c",
        "src/uh_picture_core.c",
        "include/uh_picture.h",
        "include/uh_picture_core.h",
        "include/uh_venc_floor.h",
        "src/uh_fps.c",
        "src/uh_fps_core.c",
        "include/uh_fps.h",
        "include/uh_fps_core.h",
        "src/uh_rate.c",
        "src/uh_rate_core.c",
        "include/uh_rate.h",
        "include/uh_rate_core.h",
    ):
        shutil.copyfile(HERE / name, root / name)
    for rel, old, new in edits_without(without):
        path = root / rel
        text = path.read_text()
        count = text.count(old)
        if count != 1:
            sys.exit(f"uh_pip: {rel}: anchor found {count} times (need 1): {old.strip()[:60]!r}")
        path.write_text(text.replace(old, new))
    print("uh_pip, uh_thermal, uh_zone, uh_flicker, uh_picture, uh_fps, uh_rate, resilience «uhyliant», Opus tuning + DTX, bitrate floor 64: added to Waybeam")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
