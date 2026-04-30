#!/usr/bin/env python3
"""Step 1.5 probe: does the server accept reusing the same session-id across
multiple back-to-back StreamConversation RPCs without an EndConversation in
between?

Strategy:
  1. open a single grpc.insecure_channel
  2. issue StreamConversation #1 with session-id=S, upload a few seconds of
     PCM noise, drain server events until the stream finishes (server is
     expected to AudioComplete + END_STREAM)
  3. WITHOUT calling EndConversation, immediately issue StreamConversation #2
     on the SAME channel with the SAME session-id S; upload audio again
  4. report what the server does for stream #2:
       - if it returns AudioOutput / AudioComplete normally  -> verdict "A-route OK"
       - if it END_STREAMs immediately or RST_STREAMs        -> verdict "A-route DEAD"
       - any other gRPC error                                -> verdict "A-route depends on err"

Usage:
  python3 tools/probe_sid_reuse.py [--rounds N] [--audio-seconds T] ...

This runs against the same gRPC server the firmware talks to, so set
COLLAR_CONV_HOST/COLLAR_CONV_PORT env vars to override.
"""
import argparse
import importlib
import os
import random
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import grpc


DEFAULT_HOST = "traini-grpc-collar-dev-nlb-06c70e7556ee7ab5.elb.us-east-1.amazonaws.com"
DEFAULT_PORT = 50051
DEFAULT_USER_ID = "CollarOne"
SAMPLE_RATE = 24000
CHANNELS = 1
BIT_DEPTH = 16
ENCODING = "pcm16"


def log(msg):
    print(time.strftime("[%H:%M:%S] ") + msg, flush=True)


def compile_proto(repo_root, out_dir):
    proto = repo_root / "protocol" / "traini.proto"
    subprocess.run(
        [sys.executable, "-m", "grpc_tools.protoc",
         f"-I{proto.parent}",
         f"--python_out={out_dir}",
         f"--grpc_python_out={out_dir}",
         str(proto)],
        check=True,
    )
    sys.path.insert(0, str(out_dir))
    return importlib.import_module("traini_pb2"), importlib.import_module("traini_pb2_grpc")


def envelope_sine_pcm(samples, sample_rate, phase0_samples, rng):
    """Mirror components/bsp/microphone_input.c shape: 1 s cycle =
    200 ms attack (cos rise) / 400 ms sustain / 200 ms release (cos fall)
    / 200 ms silence, on top of a 440 Hz tone with light LCG noise."""
    import math
    out = bytearray()
    cycle_ms = 1000
    sustain_amp = 18000.0     # roughly matches firmware BSP_QEMU_MIC_BASE_AMPL
    noise_amp = 1000
    f = 440.0
    for i in range(samples):
        n = phase0_samples + i
        ms_within = int((n * 1000 // sample_rate) % cycle_ms)
        if ms_within < 200:
            env = 0.5 * (1.0 - math.cos(math.pi * ms_within / 200.0))
        elif ms_within < 600:
            env = 1.0
        elif ms_within < 800:
            env = 0.5 * (1.0 + math.cos(math.pi * (ms_within - 600) / 200.0))
        else:
            env = 0.0
        v = sustain_amp * env * math.sin(2.0 * math.pi * f * n / sample_rate)
        v += rng.randint(-noise_amp, noise_amp)
        v = max(-32760.0, min(32760.0, v))
        out += struct.pack("<h", int(v))
    return bytes(out)


def make_request_iter(traini_pb2, audio_seconds, chunk_ms, seed):
    fmt = traini_pb2.AudioFormat(
        sample_rate=SAMPLE_RATE, channels=CHANNELS,
        bit_depth=BIT_DEPTH, encoding=ENCODING,
    )
    samples_per_chunk = int(SAMPLE_RATE * CHANNELS * chunk_ms / 1000)
    rng = random.Random(seed)
    total = int(audio_seconds * 1000 / chunk_ms)
    next_send = time.monotonic()
    phase = 0
    for seq in range(1, total + 1):
        pcm = envelope_sine_pcm(samples_per_chunk, SAMPLE_RATE, phase, rng)
        phase += samples_per_chunk
        now_ms = int(time.time() * 1000)
        yield traini_pb2.AudioChunk(
            audio_data=pcm, format=fmt, sequence_number=seq,
            timestamp=traini_pb2.Timestamp(seconds=now_ms // 1000,
                                            nanos=(now_ms % 1000) * 1_000_000),
        )
        next_send += chunk_ms / 1000
        s = next_send - time.monotonic()
        if s > 0:
            time.sleep(s)


def run_one_round(stub, traini_pb2, sid, user_id, audio_seconds, round_idx):
    metadata = (("user-id", user_id), ("session-id", sid))
    log(f"--- ROUND {round_idx}: StreamConversation sid={sid} (no EndConversation in between) ---")
    rx_evt = 0
    rx_audio_bytes = 0
    seen_audio_complete = False
    err_code = None
    err_details = None
    t0 = time.monotonic()
    try:
        responses = stub.StreamConversation(
            make_request_iter(traini_pb2, audio_seconds, 20, seed=round_idx * 1000),
            metadata=metadata,
            timeout=audio_seconds + 30.0,
        )
        for event in responses:
            rx_evt += 1
            which = event.WhichOneof("event")
            if which == "audio_output":
                n = len(event.audio_output.audio_data)
                rx_audio_bytes += n
                if rx_evt <= 3 or rx_evt % 25 == 0:
                    log(f"  RX[{rx_evt}] audio_output seq={event.audio_output.sequence_number} bytes={n}")
            elif which == "audio_complete":
                seen_audio_complete = True
                log(f"  RX[{rx_evt}] audio_complete total_chunks={event.audio_complete.total_chunks}")
            elif which == "error":
                log(f"  RX[{rx_evt}] error code={event.error.code} message={event.error.message}")
            else:
                log(f"  RX[{rx_evt}] event={which}")
    except grpc.RpcError as exc:
        err_code = exc.code()
        err_details = exc.details()
        log(f"  RPC ended: code={err_code.name} details={err_details!r}")
    dt = time.monotonic() - t0
    log(f"  ROUND {round_idx} summary: dt={dt:.2f}s rx_evt={rx_evt} rx_audio_bytes={rx_audio_bytes} "
        f"audio_complete={seen_audio_complete} err={err_code.name if err_code else None}")
    return {
        "round": round_idx,
        "dt_s": dt,
        "rx_evt": rx_evt,
        "rx_audio_bytes": rx_audio_bytes,
        "audio_complete": seen_audio_complete,
        "err_code": err_code.name if err_code else None,
        "err_details": err_details,
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--host", default=os.getenv("COLLAR_CONV_HOST", DEFAULT_HOST))
    p.add_argument("--port", type=int, default=int(os.getenv("COLLAR_CONV_PORT", DEFAULT_PORT)))
    p.add_argument("--user-id", default=os.getenv("COLLAR_CONV_USER_ID", DEFAULT_USER_ID))
    p.add_argument("--rounds", type=int, default=3,
                   help="how many StreamConversation RPCs back-to-back, all using the SAME sid")
    p.add_argument("--audio-seconds", type=float, default=4.0)
    p.add_argument("--inter-round-sleep", type=float, default=0.5)
    p.add_argument("--connect-timeout", type=float, default=15.0)
    p.add_argument("--also-end", action="store_true",
                   help="also call EndConversation after the last round (for cleanup symmetry)")
    args = p.parse_args()

    repo_root = Path(__file__).resolve().parents[1]
    sid = f"probe-{int(time.time() * 1000)}"
    target = f"{args.host}:{args.port}"
    log(f"target={target} user-id={args.user_id} sid={sid} rounds={args.rounds} audio={args.audio_seconds}s/round")

    with tempfile.TemporaryDirectory(prefix="probe_grpc_") as td:
        traini_pb2, traini_pb2_grpc = compile_proto(repo_root, Path(td))
        with grpc.insecure_channel(target, options=[
            ("grpc.max_receive_message_length", 16 * 1024 * 1024),
            ("grpc.max_send_message_length", 16 * 1024 * 1024),
        ]) as channel:
            grpc.channel_ready_future(channel).result(timeout=args.connect_timeout)
            stub = traini_pb2_grpc.ConversationServiceStub(channel)
            log("channel ready")

            results = []
            for r in range(1, args.rounds + 1):
                results.append(run_one_round(stub, traini_pb2, sid, args.user_id,
                                             args.audio_seconds, r))
                if r < args.rounds and args.inter_round_sleep > 0:
                    time.sleep(args.inter_round_sleep)

            if args.also_end:
                log(f"calling EndConversation sid={sid}")
                try:
                    summary = stub.EndConversation(
                        traini_pb2.EndConversationRequest(session_id=sid),
                        metadata=(("user-id", args.user_id), ("session-id", sid)),
                        timeout=10.0,
                    )
                    log(f"EndConversation OK summary.session_id={summary.session_id!r}")
                except grpc.RpcError as exc:
                    log(f"EndConversation RPC ended: code={exc.code().name} details={exc.details()!r}")

    print()
    print("=" * 70)
    print("VERDICT")
    print("=" * 70)
    n_ok = sum(1 for r in results if r["audio_complete"])
    n_empty = sum(1 for r in results if r["rx_evt"] == 0)
    n_err = sum(1 for r in results if r["err_code"] is not None
                and r["err_code"] not in ("OK",))
    for r in results:
        print(f"  round {r['round']}: dt={r['dt_s']:.1f}s rx_evt={r['rx_evt']:>3} "
              f"audio_complete={r['audio_complete']} err={r['err_code']}")
    print(f"summary: {n_ok}/{len(results)} rounds reached audio_complete; "
          f"{n_empty} rounds got 0 server events; {n_err} rounds errored")

    if n_ok == len(results):
        print("VERDICT = A-route OK: server accepts repeated StreamConversation with same sid.")
        return 0
    if n_ok == 0:
        print("VERDICT = A-route DEAD: server rejected every same-sid stream after the first.")
        return 2
    if n_ok >= 1:
        print(f"VERDICT = A-route PARTIAL ({n_ok}/{len(results)}): server accepts some but not all repeats.")
        return 3
    return 1


if __name__ == "__main__":
    sys.exit(main())
