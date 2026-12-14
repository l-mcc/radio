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
	snr: plots rspdx's band scans as they come out of shack's feed port (127.0.0.1:8710), two windows: the median signal and the noise floor
	snr.py [band]: just that band (MW, 80m, 40m, 20m); none: whatever band is in view, starting over when it changes
	each window has its own SMA picker: a simple moving average over that many scans (one a minute: minutes), drawn over the faded raw line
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


class Plot:		# one value of the scans on local time, one window: the raw line, and an SMA over it if one is picked
	SMAS = ('off', '5', '10', '15', '30', '60')		# scans (one a minute)

	'''-------------------------------------------------------------------
		key: the scan's field; what: the window's name; unit: the y axis
	-------------------------------------------------------------------'''

	def __init__(self, feed, key, what, unit, color):
		self.feed, self.key, self.what, self.unit, self.color = feed, key, what, unit, color
		self.n = 0		# SMA length in scans, 0 = off
		self.fig, self.ax = plt.subplots(figsize=(10, 4.5))
		self.fig.subplots_adjust(left=0.1, right=0.86)		# room for the picker on the right
		self.fig.canvas.manager.set_window_title(f'snr: {what}')
		self.fig.text(0.885, 0.72, 'SMA, scans', fontsize=9)
		rax = self.fig.add_axes([0.875, 0.35, 0.1, 0.35])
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
		redraws everything from the feed's rows
	-------------------------------------------------------------------'''

	def draw(self, frame):
		band, rows = self.feed.get()
		ax = self.ax
		ax.clear()
		ax.grid(True, alpha=0.3)
		if not rows:
			ax.set_title('waiting for a scan from shack...')
			return
		t = [r[0] for r in rows]
		y = [r[1][self.key] for r in rows]
		lo, hi = rows[-1][1]['khz']
		title = f'{band}  {lo}-{hi} kHz   {self.what} now {y[-1]:.1f}'
		smooth = self.n and len(y) >= self.n
		ax.plot(t, y, color=self.color, lw=1 if smooth else 1.5, marker='.', alpha=0.3 if smooth else 1, label=self.what)
		if smooth:
			avg = self.sma(y, self.n)
			ax.plot(t[self.n - 1:], avg, color='black', lw=2.5, label=f'SMA {self.n}')
			title += f', SMA {self.n}: {avg[-1]:.1f}'
		elif self.n:
			title += f'   (SMA {self.n}: {self.n - len(y)} more scans)'
		ax.legend(loc='upper left')
		ax.set_title(title)
		ax.set_ylabel(self.unit, color=self.color)
		ax.xaxis.set_major_formatter(mdates.DateFormatter('%H:%M'))		# local time
		ax.set_xlabel('local time')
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
		med = Plot(feed, 'snr', 'median', 'median signal, dB over floor', 'tab:red')
		flo = Plot(feed, 'floor', 'floor', 'noise floor, dBFS/Hz', 'tab:blue')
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
