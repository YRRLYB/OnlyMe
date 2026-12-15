"""P3 Ablation: Quantifies the impact of:
1) Removing upstream keep_db energy override on Agent10's native presence head,
   replacing it with OnlyMe's dual-threshold hysteresis gate (Daily & Strict presets).
2) Controlled silence-gap short-term state reset (keeping fixed enrollment) on
   40 s continuous speaker-switching streams (AB_+6 and AC_+0).

Uses the exact AISHELL-3 74-case protocol from output/OnlyMe/bench/experiment.py
and first-300ms onset check from output/OnlyMe/bench/guard.py.
"""
import json
import sys
from pathlib import Path
import numpy as np

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "output" / "OnlyMe" / "bench"))
import experiment as exp  # noqa: E402


def first_activity(v):
    y = v.reshape(-1, exp.HOP).astype("float64")
    level = np.sqrt(np.mean(y * y, axis=1))
    i = np.flatnonzero(level > level.max() * 0.05)
    return int(i[0] * exp.HOP) if len(i) else 0


def run_agent10_custom_gate(cache: Path, ref, x, *,
                            open_th: float | None,
                            close_th: float | None,
                            hold_frames: int,
                            silence_reset_frames: int | None = None):
    """Runs pinned Agent10 ONNX step-by-step (10 ms) with fixed enrollment,
    extracting raw TSE audio + native gate probability (NO keep_db override!)."""
    folder = exp.check("agent10", cache)
    ext = exp.Extractor("agent10", cache, 10)
    # Disable upstream gate so we inspect raw TSE + native gate logit cleanly
    s = ext.make(folder, num_threads=1, live_enroll=False, max_frames=1, gate="off")
    s.set_enrollment(ref)

    hop, win, R = s.hop, s.win, s.R
    out_chunks = []
    probs = []
    is_open = (open_th is None)
    hold_rem = 0
    g_prev = 0.0
    w2 = s.w * s.w
    quiet_frames = 0
    armed = False

    def step_one(chunk160):
        nonlocal is_open, hold_rem, g_prev, quiet_frames, armed
        x_cat = np.concatenate([s.inbuf, chunk160])
        s.inbuf = x_cat[-s.delay:].copy()
        frame = x_cat * s.w
        X = np.fft.rfft(frame, n=win)
        p = np.array([s.t], dtype=np.int64)
        ang = np.remainder(p[:, None].astype(np.float64) * s.inv[None], 2.0 * np.pi)
        old = (s.pos[None] >= 0) & (s.pos[None] > p[:, None] - s.window)
        new = np.array([[True]])
        bias = np.where(np.concatenate([old, new], 1), 0.0, -1e9).astype(np.float32)[None, None]
        feed = {
            "re": X.real.astype(np.float32)[None, None],
            "im": X.imag.astype(np.float32)[None, None],
            "emb": s.emb,
            "cos": np.cos(ang).astype(np.float32),
            "sin": np.sin(ang).astype(np.float32),
            "bias": bias,
            **s.states,
        }
        for i in range(s.L):
            feed[f"k{i}"], feed[f"v{i}"] = s.k[i], s.v[i]
        outs = s.step.run(None, feed)
        yre, yim, knew, vnew = outs[:4]
        for scfg, v in zip(s.cfg["states"], outs[4:4 + s.n_states]):
            s.states[scfg["name"]] = v
        slot = int(s.t % R)
        for i in range(s.L):
            s.k[i][:, :, slot:slot + 1] = knew[i]
            s.v[i][:, :, slot:slot + 1] = vnew[i]
        s.pos[slot] = s.t
        s.t += 1

        y_fr = np.fft.irfft(yre[0, 0] + 1j * yim[0, 0], n=win).astype(np.float32) * (s.w / s.norm)
        acc = np.zeros(win, np.float32)
        acc[:s.delay] += s.outbuf
        acc += y_fr
        s.outbuf = acc[hop:].copy()
        y_hop = acc[:hop].copy()

        logit = float(np.clip(outs[4 + s.n_states][0, 0], -40.0, 40.0))
        prob = float(1.0 / (1.0 + np.exp(-logit)))
        probs.append(prob)

        if open_th is not None:
            if is_open:
                if prob >= close_th:
                    hold_rem = hold_frames
                elif hold_rem > 0:
                    hold_rem -= 1
                else:
                    is_open = False
            else:
                if prob >= open_th:
                    is_open = True
                    hold_rem = hold_frames
            g_cur = 1.0 if is_open else 0.0
            env = g_prev * w2[hop:] + g_cur * w2[:hop]
            y_hop *= env
            g_prev = g_cur

        if silence_reset_frames is not None:
            if exp.rms(chunk160) < 0.003 and exp.rms(y_hop) < 0.003:
                quiet_frames += 1
                if quiet_frames >= silence_reset_frames and armed:
                    # Reset short-term KV/LSTM state ONLY; keep fixed enrollment s.emb!
                    s.pos[:] = -1
                    s.t = 0
                    for i in range(s.L):
                        s.k[i].fill(0.0)
                        s.v[i].fill(0.0)
                    for st in s.states.values():
                        st.fill(0.0)
                    armed = False
            else:
                quiet_frames = 0
                armed = True

        return y_hop

    for j in range(0, len(x), hop):
        out_chunks.append(step_one(x[j:j + hop]))
    # Tail flush (delay + hop = 320 zeros)
    out_chunks.append(step_one(np.zeros(hop, np.float32)))
    out_chunks.append(step_one(np.zeros(hop, np.float32)))
    s.close()
    y = np.concatenate(out_chunks)[s.delay:s.delay + len(x)]
    return y, np.asarray(probs, dtype=np.float32)


def main():
    cache = ROOT / "models_cache"
    refs, src = exp.build_sources(exp.check("samples", cache))
    cases = list(exp.make_cases(src, quick=False))

    configs = [
        ("agent10_upstream_default", None, None, 0, None, True),
        ("onlyme_gate_off", None, None, 0, None, False),
        ("onlyme_gate_daily", 0.55, 0.25, 8, None, False),
        ("onlyme_gate_strict", 0.72, 0.40, 4, None, False),
    ]

    report = {}
    for label, open_th, close_th, hold_fr, sreset, use_upstream in configs:
        rows = []
        solo_prefix_drops = 0
        absent_prefix_leaks = 0
        if use_upstream:
            eng = exp.Extractor("agent10", cache, 10)
            for item in cases:
                y, _, _, _ = eng.run(refs[item[3]], item[2])
                r = exp.evaluate(item, y)
                if item[1] in ("solo", "absent"):
                    st = first_activity(item[2])
                    lvl = exp.db(exp.rms(y[st:st + 4800])) - exp.db(exp.rms(item[2][st:st + 4800]))
                    if item[1] == "solo" and lvl < -10.0:
                        solo_prefix_drops += 1
                    if item[1] == "absent" and lvl >= -10.0:
                        absent_prefix_leaks += 1
                rows.append(r)
        else:
            for item in cases:
                y, _ = run_agent10_custom_gate(cache, refs[item[3]], item[2],
                                               open_th=open_th, close_th=close_th,
                                               hold_frames=hold_fr, silence_reset_frames=sreset)
                r = exp.evaluate(item, y)
                if item[1] in ("solo", "absent"):
                    st = first_activity(item[2])
                    lvl = exp.db(exp.rms(y[st:st + 4800])) - exp.db(exp.rms(item[2][st:st + 4800]))
                    if item[1] == "solo" and lvl < -10.0:
                        solo_prefix_drops += 1
                    if item[1] == "absent" and lvl >= -10.0:
                        absent_prefix_leaks += 1
                rows.append(r)

        summ = exp.summarize(rows)
        # Count bilateral wins on equal-level pairs and all pairs
        by_pair = {}
        for r in rows:
            if r["kind"] == "pair":
                by_pair.setdefault(r["case"], []).append(r)
        all_bilat = sum(all(t["target_margin_db"] is not None and t["target_margin_db"] > 0 for t in g) for g in by_pair.values())
        eq_bilat = sum(all(t["target_margin_db"] is not None and t["target_margin_db"] > 0 for t in g) for g in by_pair.values() if g[0]["sir_db"] == 0)

        entry = {
            "bilateral_all": f"{all_bilat}/18",
            "bilateral_equal": f"{eq_bilat}/6",
            "pair_delta_median_db": summ["pair"]["delta_db"]["median"],
            "equal_delta_median_db": summ["0"]["delta_db"]["median"],
            "solo_level_delta_median_db": summ["solo"]["clean_delta_rms_db"]["median"],
            "solo_first300ms_drop_10db": f"{solo_prefix_drops}/4",
            "absent_attenuation_median_db": summ["absent"]["attenuation_db"]["median"],
            "absent_silent_count": f"{summ['absent']['silent']}/12",
            "absent_first300ms_leak_within_10db": f"{absent_prefix_leaks}/12",
            "neither_attenuation_median_db": summ["neither"]["attenuation_db"]["median"],
            "neither_silent_count": f"{summ['neither']['silent']}/6",
            "noise_silent_count": f"{summ['noise']['silent']}/4",
        }
        report[label] = entry
        print(f"[{label}] absent_med={entry['absent_attenuation_median_db']:.2f} dB (silent {entry['absent_silent_count']}), "
              f"absent_prefix_leak={entry['absent_first300ms_leak_within_10db']}, "
              f"solo_prefix_drop={entry['solo_first300ms_drop_10db']}, "
              f"eq_delta={entry['equal_delta_median_db']:+.2f} dB, bilat={entry['bilateral_all']}", flush=True)

    # Continuity AC_+0 & AB_+6 ablation: with vs without controlled silence-gap state reset
    cont_report = {}
    for case_name in ("AB_+6", "AC_+0"):
        pair = next(i for i in cases if i[0] == case_name and i[3] == "A")
        _, _, mixture, ref, _, target, other, overlap = pair
        bed = np.asarray(mixture - target, dtype=np.float32)
        active_b = exp.mask(other)
        signal = np.concatenate([bed, mixture, bed, mixture, bed])

        cont_report[case_name] = {}
        for tag, sreset in [("daily_no_reset", None), ("daily_silence_reset_400ms", 40)]:
            y, _ = run_agent10_custom_gate(cache, refs[ref], signal,
                                           open_th=0.55, close_th=0.25, hold_frames=8,
                                           silence_reset_frames=sreset)
            sec_out = []
            for i, part in enumerate(np.split(y, 5)):
                m = overlap if i % 2 else active_b
                silent = bool(exp.rms(part[m]) < 1e-8)
                if i % 2:
                    a = exp.sisdr(target[m], part[m])
                    b = exp.sisdr(other[m], part[m])
                    sec_out.append({
                        "kind": "pair",
                        "silent": silent,
                        "delta_db": None if a is None else round(a - exp.sisdr(target[m], mixture[m]), 3),
                        "target_margin_db": None if (a is None or b is None) else round(a - b, 3),
                    })
                else:
                    sec_out.append({
                        "kind": "absent",
                        "silent": silent,
                        "attenuation_db": None if silent else round(exp.db(exp.rms(bed[m])) - exp.db(exp.rms(part[m])), 3),
                    })
            cont_report[case_name][tag] = sec_out
            print(f"[CONT {case_name} {tag}] {sec_out}", flush=True)

    out_path = ROOT / "runs_14600kf" / "p3_ablation.json"
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps({"benchmark_74": report, "continuity_40s": cont_report}, indent=2), encoding="utf-8")
    print("Saved:", out_path)


if __name__ == "__main__":
    main()
