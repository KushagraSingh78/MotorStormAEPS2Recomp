import csv
import math
import os
import re
import sys
import wave
from array import array

try:
    import numpy as np
except ImportError:
    np = None


def read_wav_stereo(path):
    with wave.open(path, "rb") as wf:
        ch = wf.getnchannels()
        sw = wf.getsampwidth()
        sr = wf.getframerate()
        nf = wf.getnframes()
        raw = wf.readframes(nf)
    samples = array("h")
    samples.frombytes(raw)
    return sr, ch, sw, samples


def analyze_stem(path, t0_sec=50.0, t1_sec=90.0):
    if not os.path.exists(path):
        return {"error": f"missing {path}"}
    sr, ch, sw, samples = read_wav_stereo(path)
    total_frames = len(samples) // ch
    dur_sec = total_frames / float(sr)
    i0 = min(total_frames, max(0, int(t0_sec * sr)))
    i1 = min(total_frames, max(i0, int(t1_sec * sr)))
    if i1 - i0 < sr:
        return {"error": f"too short ({dur_sec:.1f}s) for [{t0_sec},{t1_sec})"}

    win = max(1, int(round(0.005 * sr)))  # 5 ms = 240 samples -> 200 Hz envelope
    n_seg = i1 - i0
    if np is not None:
        arr = np.frombuffer(samples, dtype=np.int16).reshape(-1, ch)[i0:i1]
        mono = arr.astype(np.float64).mean(axis=1) / 32768.0
        peak = float(np.max(np.abs(arr))) / 32768.0
        rms = float(np.sqrt(np.mean(mono * mono)))
        diffs = np.abs(np.diff(arr.astype(np.int32), axis=0))
        dmax = np.max(diffs, axis=1)
        spikes_16k = int(np.sum(dmax > 16000))
        spikes_8k = int(np.sum(dmax > 8000))

        m_blocks = len(mono) // win
        env = np.sqrt(np.mean(mono[: m_blocks * win].reshape(m_blocks, win) ** 2, axis=1))
        # Dropout runs: 5ms windows < 0.001 where active neighborhood exists
        drop_runs = 0
        in_drop = False
        active_thresh = 0.02
        env_mean = float(np.mean(env))
        for e in env:
            if env_mean > active_thresh and e < 0.0008:
                if not in_drop:
                    drop_runs += 1
                    in_drop = True
            else:
                in_drop = False

        env_ac = env - np.mean(env)
        freqs = np.fft.rfftfreq(len(env_ac), d=0.005)
        mag = np.abs(np.fft.rfft(env_ac))
        dc = float(np.sum(env)) / max(1, len(env))
        band_mask = (freqs >= 10.0) & (freqs <= 40.0)
        band_pow = float(np.sum(mag[band_mask] ** 2)) / max(1, len(env) ** 2)
        if np.any(band_mask):
            band_freqs = freqs[band_mask]
            band_mags = mag[band_mask]
            pk_idx = int(np.argmax(band_mags))
            peak_mod_hz = float(band_freqs[pk_idx])
            peak_mod_amp = float(band_mags[pk_idx]) / max(1, len(env))
        else:
            peak_mod_hz, peak_mod_amp = 0.0, 0.0
    else:
        raise RuntimeError("numpy required for fast FFT analysis")

    return {
        "dur_sec": dur_sec,
        "frames_analyzed": n_seg,
        "rms": rms,
        "peak": peak,
        "spikes_16k": spikes_16k,
        "spikes_8k": spikes_8k,
        "drop_runs_5ms": drop_runs,
        "env_mean": float(np.mean(env)),
        "mod_10_40_pow": band_pow,
        "mod_peak_hz": peak_mod_hz,
        "mod_peak_amp": peak_mod_amp,
        "mod_ratio": (peak_mod_amp / dc) if dc > 1e-9 else 0.0,
    }


def analyze_peaks_csv(path, t0_sec=50.0, t1_sec=90.0):
    if not os.path.exists(path):
        return {}
    rows = []
    with open(path, "r", newline="") as f:
        r = csv.DictReader(f)
        for row in r:
            t = float(row["t_sec"])
            if t0_sec <= t <= t1_sec:
                rows.append(row)
    if not rows:
        return {"rows": 0}
    dts = [float(r["cb_dt_ms"]) for r in rows if float(r["cb_dt_ms"]) > 0]
    locks = [float(r["lock_us"]) for r in rows]
    pres = [float(r["peak_pre"]) for r in rows]
    c0s = [float(r["peak_c0"]) for r in rows]
    c1s = [float(r["peak_c1"]) for r in rows]
    lims = [float(r["limit_frac"]) for r in rows]
    spks = [int(r["step_spikes"]) for r in rows]
    return {
        "rows": len(rows),
        "cb_dt_avg": sum(dts) / len(dts) if dts else 0.0,
        "cb_dt_max": max(dts) if dts else 0.0,
        "lock_avg_us": sum(locks) / len(locks),
        "lock_max_us": max(locks),
        "peak_pre_max": max(pres),
        "peak_pre_avg": sum(pres) / len(pres),
        "peak_c0_max": max(c0s),
        "peak_c1_max": max(c1s),
        "lim_avg_pct": 100.0 * sum(lims) / len(lims),
        "lim_max_pct": 100.0 * max(lims),
        "csv_spikes": sum(spks),
    }


def analyze_err_diag(path, t0_sec=50.0, t1_sec=90.0):
    if not os.path.exists(path):
        return []
    pat = re.compile(r"^\[audio-diag\] t=([0-9.]+)s ")
    out = []
    dma_hits = []
    with open(path, "r", errors="replace") as f:
        for line in f:
            line = line.strip()
            if line.startswith("[audio-diag:dma-hit]"):
                dma_hits.append(line)
            m = pat.match(line)
            if m:
                t = float(m.group(1))
                if t0_sec <= t <= t1_sec:
                    out.append(line)
    return out, dma_hits


def main():
    if len(sys.argv) < 2:
        print("Usage: analyze_audio_diag.py <wav_base1> [<wav_base2> ...] [t0 t1]")
        sys.exit(1)

    t0, t1 = 50.0, 90.0
    bases = []
    for a in sys.argv[1:]:
        bases.append(a)

    for base in bases:
        print("=" * 80)
        print(f"CAPTURE: {base} (window [{t0:.0f}s .. {t1:.0f}s])")
        for stem in ("final", "core0", "core1"):
            res = analyze_stem(f"{base}_{stem}.wav", t0, t1)
            print(f"  stem={stem:5s}: {res}")
        pk = analyze_peaks_csv(f"{base}_peaks.csv", t0, t1)
        print(f"  peaks_csv : {pk}")
        diags, dma_hits = analyze_err_diag(f"{base}.err.log", t0, t1)
        print(f"  dma_hits_total={len(dma_hits)} (first 5):")
        for h in dma_hits[:5]:
            print(f"    {h}")
        print(f"  audio-diag lines in [{t0:.0f}s..{t1:.0f}s]: {len(diags)} (showing up to 15):")
        for d in diags[:15]:
            print(f"    {d}")


if __name__ == "__main__":
    main()
