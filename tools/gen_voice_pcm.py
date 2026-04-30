#!/usr/bin/env python3
"""
Synthesize a short English sentence to 16-bit mono PCM at 24000 Hz using
libespeak-ng via ctypes, then emit a C header (test_voice_pcm.h) plus a
companion .raw file for inspection. No system installs needed beyond the
already-present libespeak-ng.so.

Output:
  components/bsp/test_voice_pcm.h    -- C array kTestVoicePcm[N]
  /tmp/voice_24k.raw                 -- raw 24k/mono/s16 PCM (for sox/ffplay)
"""
from __future__ import annotations
import ctypes
import ctypes.util
import os
import struct
import sys
import wave

PHRASE = "Hello, what is the weather today? Tell me a short story."
TARGET_RATE = 24000

# ---- espeak-ng C bindings ----
# espeakINITIALIZE_PHONEMES_TRACE=2, AUDIO_OUTPUT_RETRIEVAL=0, AUDIO_OUTPUT_SYNCHRONOUS=2
AUDIO_OUTPUT_SYNCHRONOUS = 2
ESPEAK_CHARS_AUTO = 0
espeakCHARS_UTF8 = 1
espeakSSML = 0x10
espeakPHONEMES = 0x100
ESPEAK_OK = 0

lib = ctypes.CDLL("libespeak-ng.so.1")

# int espeak_Initialize(audio_output, buf_length, path, options)
lib.espeak_Initialize.restype = ctypes.c_int
lib.espeak_Initialize.argtypes = [ctypes.c_int, ctypes.c_int,
                                  ctypes.c_char_p, ctypes.c_int]

# espeak_ERROR espeak_SetVoiceByName(const char *name)
lib.espeak_SetVoiceByName.restype = ctypes.c_int
lib.espeak_SetVoiceByName.argtypes = [ctypes.c_char_p]

# typedef struct events ... not needed if we use a plain SynthCallback that
# just appends raw PCM frames.
SynthCallback = ctypes.CFUNCTYPE(
    ctypes.c_int,                   # return: 0=continue
    ctypes.POINTER(ctypes.c_short), # wav samples (s16)
    ctypes.c_int,                   # numsamples (0 = stream end)
    ctypes.c_void_p                 # events*
)

# void espeak_SetSynthCallback(t_espeak_callback *)
lib.espeak_SetSynthCallback.restype = None
lib.espeak_SetSynthCallback.argtypes = [SynthCallback]

# espeak_ERROR espeak_Synth(text, size, position, position_type, end_position,
#                           flags, unique_id, user_data)
lib.espeak_Synth.restype = ctypes.c_int
lib.espeak_Synth.argtypes = [ctypes.c_void_p, ctypes.c_size_t,
                             ctypes.c_uint, ctypes.c_int, ctypes.c_uint,
                             ctypes.c_uint, ctypes.POINTER(ctypes.c_uint),
                             ctypes.c_void_p]

lib.espeak_Synchronize.restype = ctypes.c_int
lib.espeak_Synchronize.argtypes = []

lib.espeak_Terminate.restype = ctypes.c_int
lib.espeak_Terminate.argtypes = []

# ---- Initialize at espeak's native rate, then resample to 24000 ----
native_rate = lib.espeak_Initialize(AUDIO_OUTPUT_SYNCHRONOUS, 0, None, 0)
if native_rate <= 0:
    raise RuntimeError(f"espeak_Initialize failed: {native_rate}")
print(f"[gen_voice_pcm] espeak native rate = {native_rate} Hz", file=sys.stderr)

err = lib.espeak_SetVoiceByName(b"en-us")
if err != ESPEAK_OK:
    print(f"[gen_voice_pcm] WARN: SetVoiceByName=en-us err={err}, fallback default", file=sys.stderr)

samples_native: list[int] = []

def _on_synth(wav_ptr, numsamples, events):
    if numsamples > 0 and wav_ptr:
        for i in range(numsamples):
            samples_native.append(wav_ptr[i])
    return 0

cb = SynthCallback(_on_synth)
lib.espeak_SetSynthCallback(cb)

text = PHRASE.encode("utf-8")
buf = ctypes.create_string_buffer(text)
unique_id = ctypes.c_uint(0)
err = lib.espeak_Synth(ctypes.cast(buf, ctypes.c_void_p),
                       len(text) + 1,
                       0, 0, 0,
                       espeakCHARS_UTF8,
                       ctypes.byref(unique_id),
                       None)
if err != ESPEAK_OK:
    raise RuntimeError(f"espeak_Synth err={err}")
lib.espeak_Synchronize()
lib.espeak_Terminate()

print(f"[gen_voice_pcm] synthesized {len(samples_native)} samples @ {native_rate} Hz "
      f"= {len(samples_native)/native_rate:.2f}s", file=sys.stderr)

# ---- Resample to TARGET_RATE (24000) using simple linear interpolation ----
# Good enough for STT; espeak is already band-limited.
def linear_resample(samples: list[int], src: int, dst: int) -> list[int]:
    if src == dst:
        return list(samples)
    n_src = len(samples)
    if n_src < 2:
        return list(samples)
    n_dst = int(n_src * dst / src)
    out = [0] * n_dst
    for i in range(n_dst):
        srci = i * src / dst
        i0 = int(srci)
        if i0 >= n_src - 1:
            out[i] = samples[n_src - 1]
            continue
        frac = srci - i0
        s0 = samples[i0]
        s1 = samples[i0 + 1]
        v = int(s0 + (s1 - s0) * frac)
        # clamp
        if v > 32767: v = 32767
        elif v < -32768: v = -32768
        out[i] = v
    return out

samples_24k = linear_resample(samples_native, native_rate, TARGET_RATE)
print(f"[gen_voice_pcm] resampled to {len(samples_24k)} samples @ {TARGET_RATE} Hz "
      f"= {len(samples_24k)/TARGET_RATE:.2f}s", file=sys.stderr)

# ---- Append ~1.0s of silence so server-side VAD reliably segments. ----
silence = [0] * int(TARGET_RATE * 1.0)
samples_24k = silence[:int(TARGET_RATE*0.2)] + samples_24k + silence

# ---- Write raw and wav for sanity ----
raw = struct.pack("<%dh" % len(samples_24k), *samples_24k)
with open("/tmp/voice_24k.raw", "wb") as f:
    f.write(raw)
with wave.open("/tmp/voice_24k.wav", "wb") as w:
    w.setnchannels(1)
    w.setsampwidth(2)
    w.setframerate(TARGET_RATE)
    w.writeframes(raw)
print(f"[gen_voice_pcm] wrote /tmp/voice_24k.raw ({len(raw)} bytes) and /tmp/voice_24k.wav",
      file=sys.stderr)

# ---- Emit C header ----
out_h = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                     "..", "components", "bsp", "test_voice_pcm.h")
out_h = os.path.normpath(out_h)
n = len(samples_24k)
with open(out_h, "w") as f:
    f.write("// Auto-generated by tools/gen_voice_pcm.py - DO NOT EDIT BY HAND.\n")
    f.write(f"// Source phrase: {PHRASE!r}\n")
    f.write(f"// Format: PCM s16 mono @ {TARGET_RATE} Hz, padded with leading 0.2s + trailing 1.0s silence\n\n")
    f.write("#pragma once\n#include <stdint.h>\n#include <stddef.h>\n\n")
    f.write("#ifdef __cplusplus\nextern \"C\" {\n#endif\n\n")
    f.write(f"#define K_TEST_VOICE_SAMPLE_RATE_HZ {TARGET_RATE}u\n")
    f.write(f"#define K_TEST_VOICE_NUM_SAMPLES   {n}u\n\n")
    f.write("static const int16_t kTestVoicePcm[K_TEST_VOICE_NUM_SAMPLES] = {\n")
    line = "    "
    for idx, s in enumerate(samples_24k):
        if s < 0:
            tok = f"{s},"
        else:
            tok = f" {s},"
        if len(line) + len(tok) > 95:
            f.write(line.rstrip() + "\n")
            line = "    "
        line += tok + " "
    if line.strip():
        f.write(line.rstrip() + "\n")
    f.write("};\n\n")
    f.write("#ifdef __cplusplus\n}\n#endif\n")
print(f"[gen_voice_pcm] wrote {out_h} ({n} samples = {4*n} bytes C array est)", file=sys.stderr)
