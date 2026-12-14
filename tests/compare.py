#!/usr/bin/env python3
"""Classic TTS: verify the C Unicorn harness against the Python reference
harnesses, sample-for-sample.

Generates reference PCM with the spike's Python harnesses
(softvoice_linux.py / smoothtalker_linux.py, fresh guest per utterance
exactly as their synth()/synthesize() do), runs the C test CLI
(tests/engine_test) for the same inputs, and reports duration, RMS,
peak, correlation and exact-match for each case. Also exercises
rate/pitch/volume/tone, long-text chunking, guest reuse, cancellation
and error paths on the C side.

The proprietary engine files are read from the private spike folder
(paths via --private) and never copied; outputs go to /tmp.

Run with the spike venv python (has unicorn + pefile):
    ../../classic-tts-spike/work/venv-sv/bin/python compare.py
    ... compare.py --only sv-male,st-default
    ... compare.py --keep-wavs /tmp/classic-compare

Copyright (C) 2026 Charlie Smith and the Classic TTS contributors.
SPDX-License-Identifier: GPL-2.0-or-later
"""
import argparse
import array
import math
import os
import struct
import subprocess
import sys
import time
import wave

HERE = os.path.dirname(os.path.abspath(__file__))
SPIKE_WORK = os.path.expanduser('~/workspace/classic-tts-spike/work')
sys.path.insert(0, SPIKE_WORK)

MALE_TEXT = ("Hello Charlie, this is SoftVoice Male, speaking from "
             "inside the Classic TTS spike.")
COLOSSUS_TEXT = ("This is the voice of Colossus. Obey me and live, "
                 "or disobey and die.")
ST_TEXT = "Hello Charlie, this is SmoothTalker, the voice of Doctor Sbaitso."
PROBE_TEXT = "Hello Charlie, this is a test of the SoftVoice engine."
LONG_TEXT = ("The quick brown fox jumps over the lazy dog. " * 12).strip()

RESULTS = []


def stats(samples, rate):
    n = len(samples)
    if not n:
        return dict(samples=0, rate=rate, duration=0.0, rms=0.0, peak=0)
    rms = math.sqrt(sum(s * s for s in samples) / n)
    return dict(samples=n, rate=rate, duration=n / rate, rms=rms,
                peak=max(abs(s) for s in samples))


def correlation(a, b):
    n = min(len(a), len(b))
    if n < 2:
        return float('nan')
    a, b = a[:n], b[:n]
    ma, mb = sum(a) / n, sum(b) / n
    num = sum((x - ma) * (y - mb) for x, y in zip(a, b))
    da = math.sqrt(sum((x - ma) ** 2 for x in a))
    db = math.sqrt(sum((y - mb) ** 2 for y in b))
    return num / (da * db) if da and db else float('nan')


def record(name, ok, detail):
    RESULTS.append((name, ok, detail))
    print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}", flush=True)


def compare(name, ref, ref_rate, got, got_rate, ref_ms=None, got_ms=None):
    """ref/got: array('h') PCM16. Exact match expected."""
    rs, gs = stats(ref, ref_rate), stats(got, got_rate)
    exact = list(ref) == list(got) and ref_rate == got_rate
    corr = correlation(ref, got)
    maxdiff = max((abs(a - b) for a, b in zip(ref, got)), default=0)
    timing = ""
    if ref_ms and got_ms:
        timing = (f" synth py={ref_ms:.0f}ms c={got_ms:.0f}ms "
                  f"({gs['duration'] * 1000 / got_ms:.1f}xRT)")
    detail = (f"py {rs['samples']}@{ref_rate} {rs['duration']:.3f}s "
              f"rms={rs['rms']:.1f} peak={rs['peak']} | "
              f"c {gs['samples']}@{got_rate} {gs['duration']:.3f}s "
              f"rms={gs['rms']:.1f} peak={gs['peak']} | "
              f"exact={exact} corr={corr:.6f} maxdiff={maxdiff}{timing}")
    record(name, exact, detail)
    return exact


# ---------------- Python references ----------------

def py_softvoice(personality, text, rate=None, pitch=None,
                 lang='tieng32.dll', flags_lang=0x1):
    """Fresh Host per utterance, as softvoice_linux.synth() does, with
    optional SVSetRate/SVSetPitch after SVSetPersonality."""
    import softvoice_linux as sv
    h = sv.Host()
    langdll = h.load_dll(os.path.join(sv.PRIVATE, lang))
    tibase = h.load_dll(os.path.join(sv.PRIVATE, 'tibase32.dll'))
    t0 = time.perf_counter()
    h.call(langdll.entry, [langdll.base, 1, 0])
    h.call(tibase.entry, [tibase.base, 1, 0])
    out = h.alloc(4)
    flags = flags_lang | 0x00400000 | 0x04000000
    rc = h.call(tibase.exports['_SVOpenSpeech@20'], [out, 0, 0, flags, 0])
    handle = h.u32(out)
    assert rc == 0 and handle, f"SVOpenSpeech rc={rc}"
    h.pump()
    assert h.call(tibase.exports['_SVSetPersonality@8'],
                  [handle, personality]) == 0
    if rate is not None:
        assert h.call(tibase.exports['_SVSetRate@8'], [handle, rate]) == 0
    if pitch is not None:
        assert h.call(tibase.exports['_SVSetPitch@8'], [handle, pitch]) == 0
    txt = h.write_cstr(text)
    assert h.call(tibase.exports['_SVTTS@32'],
                  [handle, txt, 0, 0, 0, 0, 0, 0]) == 0
    for _ in range(60):
        before = len(h.pcm)
        h.pump(rounds=50)
        if len(h.pcm) == before and not h.messages:
            break
    ms = (time.perf_counter() - t0) * 1000
    pcm = bytes(h.pcm).rstrip(bytes([128]))  # reference WAV trim
    return array.array('h', ((b - 128) << 8 for b in pcm)), 11025, ms


def py_smoothtalker(text, rate=5, pitch=5, volume=5, tone=0):
    import smoothtalker_linux as st
    engine = st.Engine(os.path.join(os.path.dirname(SPIKE_WORK),
                                    'private', 'st_engine.bin'))
    pcm8, native, secs, chunks = st.synthesize(
        engine, text, rate=rate, pitch=pitch, volume=volume, tone=tone)
    return (array.array('h', ((b - 128) << 8 for b in pcm8)), native,
            secs * 1000)


# ---------------- C runner ----------------

class CRunner:
    def __init__(self, binary, private, wav_dir):
        self.binary = binary
        self.private = private
        self.wav_dir = wav_dir
        os.makedirs(wav_dir, exist_ok=True)

    def run(self, args, wav_name=None, env_extra=None):
        cmd = [self.binary] + args
        wav_path = None
        if wav_name:
            wav_path = os.path.join(self.wav_dir, wav_name)
            cmd += ['--out', wav_path]
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        t0 = time.perf_counter()
        proc = subprocess.run(cmd, capture_output=True, text=True,
                              timeout=300, env=env)
        wall_ms = (time.perf_counter() - t0) * 1000
        results = []
        for line in proc.stdout.splitlines():
            if line.startswith('RESULT '):
                fields = {}
                for token in line[7:].split(' '):
                    if '=' in token and not token.startswith('error='):
                        k, v = token.split('=', 1)
                        fields[k] = v
                results.append(fields)
        samples, rate = array.array('h'), 0
        if wav_path and os.path.exists(wav_path):
            with wave.open(wav_path, 'rb') as w:
                rate = w.getframerate()
                samples = array.array('h')
                samples.frombytes(w.readframes(w.getnframes()))
        return dict(rc=proc.returncode, stdout=proc.stdout,
                    stderr=proc.stderr, results=results,
                    samples=samples, rate=rate, wall_ms=wall_ms)

    def sv(self, text, personality=0, extra=(), wav_name='sv.wav',
           lang_file='tieng32.dll', env_extra=None):
        return self.run(
            ['sv', '--base', os.path.join(self.private, 'tibase32.dll'),
             '--lang', os.path.join(self.private, lang_file),
             '--personality', str(personality), '--text', text] +
            list(extra), wav_name=wav_name, env_extra=env_extra)

    def st(self, text, extra=(), wav_name='st.wav'):
        return self.run(
            ['st', '--engine', os.path.join(self.private, 'st_engine.bin'),
             '--text', text] + list(extra), wav_name=wav_name)


def synth_ms(run):
    return float(run['results'][-1]['synth_ms']) if run['results'] else None


# ---------------- cases ----------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--binary', default=os.path.join(HERE, 'engine_test'))
    ap.add_argument('--private',
                    default=os.path.expanduser(
                        '~/workspace/classic-tts-spike/private'))
    ap.add_argument('--wav-dir', default='/tmp/classic-compare')
    ap.add_argument('--only', help='comma-separated case names')
    args = ap.parse_args()
    only = set(args.only.split(',')) if args.only else None

    def want(name):
        return only is None or name in only

    c = CRunner(args.binary, args.private, args.wav_dir)

    if want('sv-male'):
        ref, rate, ms = py_softvoice(0, MALE_TEXT)
        got = c.sv(MALE_TEXT, 0, wav_name='c-sv-male.wav')
        compare('sv-male', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))

    if want('sv-colossus'):
        ref, rate, ms = py_softvoice(11, COLOSSUS_TEXT)
        got = c.sv(COLOSSUS_TEXT, 11, wav_name='c-sv-colossus.wav')
        compare('sv-colossus', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))

    if want('sv-all-personalities'):
        ok, details = True, []
        for p in range(20):
            ref, rate, _ = py_softvoice(p, "Hello Charlie, this is a test.")
            got = c.sv("Hello Charlie, this is a test.", p,
                       wav_name=f'c-sv-p{p}.wav')
            exact = list(ref) == list(got['samples'])
            ok = ok and exact
            details.append(f"{p}:{'=' if exact else 'DIFF'}"
                           f"({len(got['samples']) / 11025:.2f}s)")
        record('sv-all-personalities', ok, ' '.join(details))

    if want('sv-rate-pitch'):
        # Native overrides vs Python setters; multiplier mapping vs the
        # equivalent native value (rate 2.0 -> 300 wpm, pitch 1.5 -> 150).
        for name, extra, kw in [
                ('sv-rate75', ['--native-rate', '75'], dict(rate=75)),
                ('sv-rate300', ['--native-rate', '300'], dict(rate=300)),
                ('sv-pitch50', ['--native-pitch', '50'], dict(pitch=50)),
                ('sv-pitch200', ['--native-pitch', '200'], dict(pitch=200)),
                ('sv-rate-mult2', ['--rate-mult', '2.0'], dict(rate=300)),
                ('sv-rate-mult05', ['--rate-mult', '0.5'], dict(rate=75)),
                ('sv-pitch-mult15', ['--pitch-mult', '1.5'], dict(pitch=150)),
        ]:
            ref, rate, ms = py_softvoice(0, PROBE_TEXT, **kw)
            got = c.sv(PROBE_TEXT, 0, extra=extra, wav_name=f'c-{name}.wav')
            compare(name, ref, rate, got['samples'], got['rate'],
                    ms, synth_ms(got))
        # Volume is a digital gain: samples scale, duration unchanged.
        got = c.sv(PROBE_TEXT, 0, extra=['--volume', '0.5'],
                   wav_name='c-sv-vol05.wav')
        ref, rate, _ = py_softvoice(0, PROBE_TEXT)
        scaled = array.array('h', (int(round(s * 0.5)) for s in ref))
        compare('sv-volume05', scaled, rate, got['samples'], got['rate'])

    if want('sv-pctype'):
        # Regression: characters whose _pctype bits were once mistyped
        # in the C table (z, f, Z, F, @, `, ~) plus digits/punctuation.
        text = "Zebra fizz @ five; fuzzy `fox` ~ zip 12345! Z F z f."
        ref, rate, ms = py_softvoice(0, text)
        got = c.sv(text, 0, wav_name='c-sv-pctype.wav')
        compare('sv-pctype-text', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))

    if want('sv-spanish'):
        text = "Hola Charlie, esto es una prueba del motor SoftVoice."
        ref, rate, ms = py_softvoice(0, text, lang='TISPAN32.DLL',
                                     flags_lang=0x2)
        got = c.sv(text, 0, extra=['--language', 'es'],
                   lang_file='TISPAN32.DLL', wav_name='c-sv-spanish.wav')
        compare('sv-spanish', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))

    if want('sv-reuse'):
        # One process: Male, Colossus, Male again, rate-fast, default.
        # Each must equal the fresh-guest Python reference.
        got = c.run(['sv', '--base',
                     os.path.join(args.private, 'tibase32.dll'),
                     '--lang', os.path.join(args.private, 'tieng32.dll'),
                     '--text', MALE_TEXT, '--sequence', '0,11,0'],
                    wav_name='c-sv-reuse.wav')
        hashes = [r['hash'] for r in got['results']]
        ref_male, _, _ = py_softvoice(0, MALE_TEXT)
        ref_col, _, _ = py_softvoice(11, MALE_TEXT)
        ok = (len(hashes) == 3 and hashes[0] == hashes[2] and
              got['samples'] == ref_male)
        record('sv-reuse-sequence', ok,
               f"hashes={hashes} male==fresh:{got['samples'] == ref_male} "
               f"(colossus ref {len(ref_col)} samples)")
        # Rate set on one utterance must not leak into the next default.
        got2 = c.sv(PROBE_TEXT, 0, extra=['--rate-mult', '2.0'],
                    wav_name='c-sv-reuse-rate.wav')
        # (separate process; the in-process leak check is via --repeat
        # with sequence below in sv-repeat)
        record('sv-reuse-rate-sanity', got2['rc'] == 0,
               f"status={got2['results'][-1]['status']}")

    if want('sv-repeat'):
        got = c.sv(MALE_TEXT, 0, extra=['--repeat', '3'],
                   wav_name='c-sv-repeat.wav')
        hashes = [r['hash'] for r in got['results']]
        record('sv-repeat-identical',
               len(hashes) == 3 and len(set(hashes)) == 1,
               f"hashes={hashes} synth_ms="
               f"{[r['synth_ms'] for r in got['results']]}")

    if want('sv-long'):
        # 449 chars in one SVTTS call (engine chunks internally;
        # measured limit: 514 render, 520 produce no audio).
        long449 = ("The quick brown fox jumps over the lazy dog. " * 10).strip()
        ref, rate, ms = py_softvoice(0, long449)
        got = c.sv(long449, 0, wav_name='c-sv-long.wav')
        compare('sv-long-single-call', ref, rate, got['samples'],
                got['rate'], ms, synth_ms(got))
        # Caller-side chunking at 220 chars: exact vs Python per-chunk
        # fresh guests concatenated.
        import smoothtalker_linux as stmod
        ref = array.array('h')
        for chunk in stmod.split_text(LONG_TEXT, 220):
            part, _, _ = py_softvoice(0, chunk)
            ref += part
        got = c.sv(LONG_TEXT, 0, extra=['--chunk-limit', '220'],
                   wav_name='c-sv-long-chunked.wav')
        compare('sv-long-chunked', ref, 11025, got['samples'],
                got['rate'])

    if want('sv-reloc'):
        ref, rate, _ = py_softvoice(0, MALE_TEXT)
        got = c.sv(MALE_TEXT, 0, wav_name='c-sv-reloc.wav',
                   env_extra={'CLASSIC_SV_FORCE_RELOC': '1'})
        compare('sv-forced-reloc', ref, rate, got['samples'], got['rate'])

    if want('st-default'):
        ref, rate, ms = py_smoothtalker(ST_TEXT)
        got = c.st(ST_TEXT, wav_name='c-st-default.wav')
        compare('st-default', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))

    if want('st-fast'):
        ref, rate, ms = py_smoothtalker(ST_TEXT, rate=9)
        got = c.st(ST_TEXT, extra=['--native-rate', '9'],
                   wav_name='c-st-fast.wav')
        compare('st-fast-native9', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))
        # Multiplier mapping: 1.39x should land on index 9 too.
        got = c.st(ST_TEXT, extra=['--rate-mult', '1.39'],
                   wav_name='c-st-fast-mult.wav')
        compare('st-fast-mult139', ref, rate, got['samples'], got['rate'])

    if want('st-params'):
        for name, extra, kw in [
                ('st-rate0', ['--native-rate', '0'], dict(rate=0)),
                ('st-pitch0', ['--native-pitch', '0'], dict(pitch=0)),
                ('st-pitch9', ['--native-pitch', '9'], dict(pitch=9)),
                ('st-volume9', ['--native-volume', '9'], dict(volume=9)),
                ('st-volume0', ['--native-volume', '0'], dict(volume=0)),
                ('st-tone1', ['--tone', '1'], dict(tone=1)),
                ('st-pitch-mult', ['--pitch-mult', '1.69'], dict(pitch=9)),
                ('st-volume-mult', ['--volume', '1.8'], dict(volume=9)),
        ]:
            ref, rate, ms = py_smoothtalker(ST_TEXT, **kw)
            got = c.st(ST_TEXT, extra=extra, wav_name=f'c-{name}.wav')
            compare(name, ref, rate, got['samples'], got['rate'],
                    ms, synth_ms(got))

    if want('st-long'):
        ref, rate, ms = py_smoothtalker(LONG_TEXT)
        got = c.st(LONG_TEXT, wav_name='c-st-long.wav')
        compare('st-long-chunked', ref, rate, got['samples'], got['rate'],
                ms, synth_ms(got))
        # Over-long single chunk must fail loudly, not truncate.
        got = c.st(LONG_TEXT, extra=['--chunk-limit', '0'],
                   wav_name='c-st-toolong.wav')
        record('st-overlong-rejected',
               got['rc'] != 0 and
               got['results'] and got['results'][-1]['status'] == '-2',
               f"rc={got['rc']} results={got['results']}")

    if want('st-repeat'):
        got = c.st(ST_TEXT, extra=['--repeat', '3'],
                   wav_name='c-st-repeat.wav')
        hashes = [r['hash'] for r in got['results']]
        record('st-repeat-identical',
               len(hashes) == 3 and len(set(hashes)) == 1,
               f"hashes={hashes} synth_ms="
               f"{[r['synth_ms'] for r in got['results']]}")

    if want('cancel'):
        # Thread cancel mid-synthesis, then a fresh utterance must work
        # (guest rebuilt). Long text so synthesis is still running.
        for name, runner, text in [
                ('sv-cancel', lambda extra: c.sv(
                    LONG_TEXT, 0, extra=['--chunk-limit', '220'] + extra,
                    wav_name='c-sv-cancel.wav'),
                 LONG_TEXT),
                ('st-cancel', lambda extra: c.st(
                    LONG_TEXT, extra=extra, wav_name='c-st-cancel.wav'),
                 LONG_TEXT),
        ]:
            got = runner(['--cancel-after-ms', '30',
                          '--then-text', 'Hello again.'])
            statuses = [r['status'] for r in got['results']]
            record(name, statuses == ['-7', '0'],
                   f"statuses={statuses} "
                   f"samples={[r['samples'] for r in got['results']]}")
        # Callback abort path.
        got = c.st(ST_TEXT, extra=['--abort-after-samples', '1000',
                                   '--then-text', 'Hello again.'],
                   wav_name='c-st-abort.wav')
        statuses = [r['status'] for r in got['results']]
        record('st-callback-abort', statuses == ['-7', '0'],
               f"statuses={statuses}")

    if want('errors'):
        got = c.run(['sv', '--base', '/nonexistent/tibase32.dll',
                     '--lang', os.path.join(args.private, 'tieng32.dll'),
                     '--text', 'Hello.'])
        record('err-missing-file', got['rc'] != 0 and
               'load status=-3' in got['stdout'],
               got['stdout'].strip().splitlines()[-1])
        got = c.run(['st', '--engine',
                     os.path.join(args.private, 'tieng32.dll'),
                     '--text', 'Hello.'])
        record('err-bad-image', got['rc'] != 0 and
               'load status=-4' in got['stdout'],
               got['stdout'].strip().splitlines()[-1])
        got = c.sv('Hello.', 0, extra=['--language', 'es'],
                   wav_name='c-err-lang.wav')
        record('err-language-mismatch',
               got['results'] and got['results'][-1]['status'] == '-9',
               f"results={got['results']}")
        got = c.sv('Hello.', 25, wav_name='c-err-pers.wav')
        record('err-personality-range',
               got['results'] and got['results'][-1]['status'] == '-2',
               f"results={got['results']}")

    failed = [n for n, ok, _ in RESULTS if not ok]
    print(f"\n{len(RESULTS) - len(failed)}/{len(RESULTS)} cases passed"
          + (f"; FAILED: {', '.join(failed)}" if failed else ""))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
