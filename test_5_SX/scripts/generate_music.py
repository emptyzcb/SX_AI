#!/usr/bin/env python3
"""
Generate compact instrumental music as PCM data for ESP32 embedding.
24kHz 16-bit mono PCM. Each track ~8 seconds, ~380KB.
"""

import struct, math, os, sys

SAMPLE_RATE = 24000
AMPLITUDE = 10000

NOTE = {
    'C4':262,'D4':294,'E4':330,'F4':349,'G4':392,'A4':440,'B4':494,
    'C5':523,'D5':587,'E5':659,'F5':698,'G5':784,'A5':880,'B5':988,
    'C6':1047,'D6':1175,'R':0,
}

# Track 1: Upbeat pop, pentatonic ~8s
TRACK1 = [
    ('C5',0.2),('D5',0.2),('E5',0.3),('G5',0.25),('A5',0.35),
    ('G5',0.2),('E5',0.25),('D5',0.2),('C5',0.4),
    ('R',0.1),
    ('D5',0.2),('E5',0.2),('G5',0.25),('A5',0.3),('C6',0.4),
    ('A5',0.2),('G5',0.25),('E5',0.3),('C5',0.5),
    ('R',0.1),
    ('E5',0.25),('G5',0.25),('A5',0.35),('C6',0.3),
    ('A5',0.2),('G5',0.25),('E5',0.3),('C5',0.35),
    ('D5',0.2),('C5',0.4),
]

# Track 2: Gentle lullaby, ~8s
TRACK2 = [
    ('C5',0.35),('E5',0.3),('G5',0.4),('E5',0.3),
    ('C5',0.35),('D5',0.3),('E5',0.4),('C5',0.5),
    ('R',0.2),
    ('G4',0.3),('C5',0.3),('E5',0.35),('D5',0.3),
    ('E5',0.4),('C5',0.35),('D5',0.3),('C5',0.6),
    ('R',0.15),
    ('A4',0.3),('C5',0.3),('E5',0.35),('G5',0.4),
    ('F5',0.3),('E5',0.3),('D5',0.35),('C5',0.5),
]

# Track 3: Cheerful, ~8s
TRACK3 = [
    ('C5',0.15),('E5',0.15),('G5',0.2),('C6',0.25),
    ('G5',0.15),('E5',0.15),('C5',0.2),('G5',0.3),
    ('R',0.1),
    ('D5',0.15),('F5',0.15),('A5',0.2),('D6',0.25),
    ('A5',0.15),('F5',0.15),('D5',0.2),('A5',0.3),
    ('R',0.1),
    ('E5',0.2),('G5',0.2),('C6',0.25),('D6',0.2),
    ('C6',0.2),('A5',0.2),('G5',0.25),('E5',0.2),
    ('C5',0.15),('D5',0.15),('C5',0.4),
]


def gen_tone(freq, duration):
    n = int(SAMPLE_RATE * duration)
    samples = []
    attack = max(1, int(n * 0.03))
    release = max(1, int(n * 0.1))
    for i in range(n):
        if freq == 0:
            samples.append(0)
            continue
        t = i / SAMPLE_RATE
        val = math.sin(2 * math.pi * freq * t)
        env = 1.0
        if i < attack:
            env = i / attack
        elif i > n - release:
            env = (n - i) / release
        samples.append(int(val * AMPLITUDE * env))
    return samples


def gen_track(melody, add_bass=True):
    """Generate melody with optional bass octave doubling."""
    samples = []
    for note_name, dur in melody:
        freq = NOTE[note_name]
        melody_tone = gen_tone(freq, dur)
        if add_bass and freq > 0:
            bass_freq = freq / 2  # one octave down
            bass_tone = gen_tone(bass_freq, dur)
            # Mix: 70% melody + 30% bass
            mixed = []
            for m, b in zip(melody_tone, bass_tone):
                v = int(m * 0.7 + b * 0.25)
                if v > 28000: v = 28000
                if v < -28000: v = -28000
                mixed.append(v)
            samples.extend(mixed)
        else:
            samples.extend(melody_tone)
    return samples


def save_header(samples, var_name, filepath):
    with open(filepath, 'w', encoding='utf-8') as f:
        f.write(f'// Auto-generated music: {var_name}\n')
        f.write(f'// 24kHz 16-bit mono PCM, {len(samples)/SAMPLE_RATE:.1f}s\n')
        f.write('#include <stdint.h>\n\n')
        f.write(f'const int16_t {var_name}[] = {{\n')
        for i in range(0, len(samples), 16):
            chunk = samples[i:i+16]
            f.write('    ' + ', '.join(str(s) for s in chunk) + ',\n')
        f.write(f'}};\n')
        f.write(f'const size_t {var_name}_len = {len(samples)};\n')
    size_kb = os.path.getsize(filepath) / 1024
    print(f"  {var_name}: {len(samples)} samples, {len(samples)/SAMPLE_RATE:.1f}s, {size_kb:.0f}KB")


def main():
    out_dir = sys.argv[1] if len(sys.argv) > 1 else '.'

    tracks = [
        (TRACK1, 'music_pop'),
        (TRACK2, 'music_lullaby'),
        (TRACK3, 'music_cheerful'),
    ]

    for melody, name in tracks:
        samples = gen_track(melody)
        save_header(samples, name, os.path.join(out_dir, f'{name}.h'))

    print(f"\nDone! {len(tracks)} tracks generated.")


if __name__ == '__main__':
    main()
