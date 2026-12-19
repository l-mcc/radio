#!/usr/bin/env python3
# -*- coding: utf-8 -*-

# decode the gadgets around 433.92 MHz (weather sensors, tire pressure, remotes) from a shack I/Q recording:
#	ism.py [file.cs16]		(no file: the newest in /tmp)
# rtl_433 hears a whole recording at once, with all its noise; here each narrow slice gets an rtl_433 of its own (sudo apt install rtl-433)

import json, re, shutil, subprocess, sys, tempfile
from collections import defaultdict
from pathlib import Path

import numpy as np

FS = 500000		# shack's I/Q rate in NBFM, SSB and AM
OUT = 250000		# what rtl_433 gets
N = 1 << 19		# samples per block, about 1 s
SLICES = ((30000, 15000), (120000, 60000))		# (width, step) Hz: most gadgets, then the wide FSK ones

'''-------------------------------------------------------------------
	the recording -> slices, each at 0 Hz, each piped to its own rtl_433: one big FFT per block, a slice = its own bins back to samples
	blocks overlap by half and are joined with a Hann window (it adds up to 1)
	returns {message (JSON): [(time, slice centre in Hz)]}
-------------------------------------------------------------------'''

def decode(name):
	raw = np.memmap(name, '<i2', 'r')
	n = len(raw) // 2
	size = N * OUT // FS		# a slice's samples per block
	win = np.hanning(N + 1)[:N].astype(np.float32)
	idx = np.fft.fftfreq(size, 1 / size).astype(int)
	f = np.abs(np.fft.fftfreq(size, 1 / OUT))
	slices = []
	for width, step in SLICES:
		top = (FS * 0.45 - width / 2) // step * step		# the recording's edges are rolled off
		edge = width * 0.1
		mask = np.clip((width / 2 + edge - f) / edge, 0, 1).astype(np.float32)
		for c in np.arange(-top, top + 1, step):
			out = tempfile.TemporaryFile('w+')
			p = subprocess.Popen(['rtl_433', '-r', 'cs16:-', '-s', str(OUT), '-Y', 'autolevel', '-F', 'json'], stdin=subprocess.PIPE, stdout=out, stderr=subprocess.DEVNULL)
			slices.append({'c': c, 'bins': (idx + round(c * N / FS)) % N, 'mask': mask, 'p': p, 'out': out, 'tail': np.zeros(size // 2, np.complex64), 'gain': 0})
	for at in range(0, n - N + 1, N // 2):
		x = raw[2 * at:2 * (at + N)].astype(np.float32)
		x = np.fft.fft((x[::2] + 1j * x[1::2]) * win)
		for s in slices:
			y = np.fft.ifft(x[s['bins']] * s['mask']).astype(np.complex64)
			if not s['gain']:		# noise at about -40 dBFS, in every slice
				s['gain'] = 330 / max(float(np.median(np.abs(y[size // 4:3 * size // 4]))), 1e-9)
			head = (y[:size // 2] + s['tail']) * s['gain']
			s['tail'] = y[size // 2:]
			z = np.empty(size, np.float32)
			z[::2], z[1::2] = head.real, head.imag
			s['p'].stdin.write(np.clip(z, -32767, 32767).astype('<i2').tobytes())
		print(f'\r{(at + N) / FS:4.0f} of {n / FS:.0f} s', end='', file=sys.stderr, flush=True)
	print('\r' + ' ' * 20 + '\r', end='', file=sys.stderr)
	seen = defaultdict(list)
	for s in slices:
		s['p'].stdin.close()
	for s in slices:
		s['p'].wait()
		s['out'].seek(0)
		for line in s['out']:
			if line.startswith('{'):
				d = json.loads(line)
				m = re.fullmatch(r'@?([\d.]+)s?', str(d.pop('time', '')))
				t = float(m[1]) if m else 0
				seen[json.dumps(d)].append((t, s['c']))
	return seen
# decode

def main():
	names = [Path(x) for x in sys.argv[1:]] or sorted(Path('/tmp').glob('*.cs16'), key=lambda p: p.stat().st_mtime)[-1:]
	if not names or not names[0].is_file():
		return print('no .cs16 recording: shack > Record I/Q')
	if not shutil.which('rtl_433'):
		return print('no rtl_433: sudo apt install rtl-433')
	print(names[0])
	seen = decode(names[0])
	sure, doubt = [], []		# noise makes up a message now and then, in one slice only; a real one is heard in its neighbour too, or again later
	for msg, hits in sorted(seen.items(), key=lambda x: min(x[1])):
		(sure if len(hits) > 1 else doubt).append((json.loads(msg), hits))
	for title, rows in (('', sure), ('\nheard once, in one slice: may be noise', doubt)):
		if title and rows:
			print(title)
		for d, hits in rows:
			model = d.pop('model', '?')
			times = sorted({round(t) for t, c in hits})
			off = sorted(c for t, c in hits)[len(hits) // 2] / 1000
			print(f"{min(times):4d} s  x{len(times):<3} {off:+5.0f} kHz  {model:24} " + '  '.join(f'{k} {v}' for k, v in d.items()))
	if not seen:
		print('nothing decoded')
	return
# main

if __name__ == '__main__':
	main()
