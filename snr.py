#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import datetime, json, logging, socket, threading, time
import numpy as np
import matplotlib.pyplot as plt
import matplotlib.dates as mdates
from matplotlib.animation import FuncAnimation
from matplotlib.widgets import RadioButtons
import utils

log = logging.getLogger('snr')		# set up in main by utils.setup_logging

'''==================================================================================
	snr: plots rspdx's band scans as they come out of shack's feed port (127.0.0.1:8710): the median signal above, the noise floor below
	snr.py [band]: just that band (MW, 80m, 40m, 20m); none: whatever band is in view, starting over when it changes
	SMA picker on the right: a simple moving average over that many scans (one a minute: minutes) on both, drawn over the faded raw lines
=================================================================================='''


class Feed:		# shack's feed port, read in a thread: the scans kept, each with its local time
	PORT = 8710

	'''-------------------------------------------------------------------
	-------------------------------------------------------------------'''

	def __init__(self, band):
		self.band, self.lock = band, threading.Lock()
		self.rows, self.now, self.last = [], '', None		# (time, scan) pairs; the band they're for; the last scan seen (shack sends it again on a reconnect)
		threading.Thread(target=self.run, daemon=True).start()
		return
	# __init__

	'''-------------------------------------------------------------------
		connects, reads lines; shack not running: tries again every 5 s
	-------------------------------------------------------------------'''

	def run(self):
		while True:
			try:
				with socket.create_connection(('localhost', self.PORT)) as s:
					log.info('connected to shack')
					for line in s.makefile():
						self.add(json.loads(line))
			except OSError:
				pass
			log.info(f'no shack on port {self.PORT}, trying again in 5 s')
			time.sleep(5)
		return
	# run

	'''-------------------------------------------------------------------
		one scan line: kept if it's the band wanted
	-------------------------------------------------------------------'''

	def add(self, m):
		if m == self.last:		# the repeat a new connection gets first
			return
		self.last = m
		band = m.get('band')
		if not band or (self.band and band != self.band):
			return
		with self.lock:
			if band != self.now:		# another band in view: a new plot
				self.rows, self.now = [], band
			self.rows.append((datetime.datetime.now(), m))
		log.info(f"{band}: median {m['snr']} dB, top {m['top']} dB, {m['sig']} signals, floor {m['floor']} dBFS/Hz")
		return
	# add

	'''-------------------------------------------------------------------
		a copy to draw from
	-------------------------------------------------------------------'''

	def get(self):
		with self.lock:
			return self.now, list(self.rows)
	# get

# class Feed


class Plot:		# one window, two panels on a shared local-time axis: median over the floor (red, dB) above, the floor (blue, dBFS/Hz) below; one SMA picker for both
	SMAS = ('off', '5', '10', '15', '30', '60')		# scans (one a minute)
	PANELS = (('snr', 'median', 'median signal, dB over floor', 'tab:red'), ('floor', 'floor', 'noise floor, dBFS/Hz', 'tab:blue'))		# scan field, name, y axis, color

	'''-------------------------------------------------------------------
	-------------------------------------------------------------------'''

	def __init__(self, feed):
		self.feed = feed
		self.n = 0		# SMA length in scans, 0 = off
		self.fig, self.axs = plt.subplots(2, 1, sharex=True, figsize=(10, 8))
		self.fig.subplots_adjust(left=0.1, right=0.86, hspace=0.25)		# room for the picker on the right
		self.fig.canvas.manager.set_window_title('snr')
		self.fig.text(0.885, 0.62, 'SMA, scans', fontsize=9)
		rax = self.fig.add_axes([0.875, 0.4, 0.1, 0.21])
		self.pick = RadioButtons(rax, self.SMAS)		# kept, or it stops answering
		self.pick.on_clicked(self.picked)
		self.anim = FuncAnimation(self.fig, self.draw, interval=5000, cache_frame_data=False)		# kept, or it stops
		return
	# __init__

	'''-------------------------------------------------------------------
		an SMA length picked: redrawn now, not at the next tick
	-------------------------------------------------------------------'''

	def picked(self, label):
		self.n = 0 if label == 'off' else int(label)
		self.draw(None)
		self.fig.canvas.draw_idle()
		return
	# picked

	'''-------------------------------------------------------------------
		trailing average over the last n values: one value per full window, so it starts at the n-th scan
	-------------------------------------------------------------------'''

	@staticmethod
	def sma(y, n):
		w = np.ones(n) / n
		avg = np.convolve(y, w, mode='valid')
		return avg
	# sma

	'''-------------------------------------------------------------------
		redraws both panels from the feed's rows
	-------------------------------------------------------------------'''

	def draw(self, frame):
		band, rows = self.feed.get()
		for ax in self.axs:
			ax.clear()
			ax.grid(True, alpha=0.3)
		if not rows:
			self.fig.suptitle('waiting for a scan from shack...')
			return
		t = [r[0] for r in rows]
		lo, hi = rows[-1][1]['khz']
		smooth = self.n and len(t) >= self.n
		head = f'{band}  {lo}-{hi} kHz'
		if self.n and not smooth:
			head += f'   (SMA {self.n}: {self.n - len(t)} more scans)'
		self.fig.suptitle(head)
		for ax, (key, what, unit, color) in zip(self.axs, self.PANELS):
			y = [r[1][key] for r in rows]
			title = f'{what} now {y[-1]:.1f}'
			ax.plot(t, y, color=color, lw=1 if smooth else 1.5, marker='.', alpha=0.3 if smooth else 1, label=what)
			if smooth:
				avg = self.sma(y, self.n)
				ax.plot(t[self.n - 1:], avg, color='black', lw=2.5, label=f'SMA {self.n}')
				title += f', SMA {self.n}: {avg[-1]:.1f}'
			ax.legend(loc='upper left')
			ax.set_title(title, fontsize=10)
			ax.set_ylabel(unit, color=color)
		self.axs[1].xaxis.set_major_formatter(mdates.DateFormatter('%H:%M'))		# local time
		self.axs[1].set_xlabel('local time')
		return
	# draw

# class Plot


if __name__ == '__main__':
	import os
	import sys
	import re

	try:
		app = 'snr'
		logg = utils.setup_logging(name=app, logfile=f'{app}.log', level=logging.INFO, console=True)
		hn, cron, cwd, vscode, machine = utils.setup()

		if vscode:
			# sys.argv.append('40m')
			pass

		utils.blank(logg)
		logg.info('starting...')

		# ---------------------------------------------------------------------------------------------------

		band = sys.argv[1] if len(sys.argv) > 1 else ''
		feed = Feed(band)
		p = Plot(feed)
		plt.show()

		# ---------------------------------------------------------------------------------------------------

		pass
	except KeyboardInterrupt:
		pass
	except Exception as e:
		print('\n' + utils.mkexs(e) + repr(e))
	finally:
		logg.info('finally')
		logging.shutdown()
		pass
