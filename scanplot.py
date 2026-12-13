#!/usr/bin/env python3
# -*- coding: utf-8 -*-

import datetime, json, logging, socket, threading, time
import matplotlib.pyplot as plt
import matplotlib.dates as mdates
from matplotlib.animation import FuncAnimation
import utils

log = logging.getLogger('scanplot')		# set up in main by utils.setup_logging

'''==================================================================================
	scanplot: plots rspdx's band scans as they come out of shack's feed port (127.0.0.1:8710)
	scanplot.py [band]: just that band (MW, 80m, 40m, 20m); none: whatever band is in view, starting over when it changes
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


class Plot:		# one panel on local time: median signal over the floor (red, left axis, dB) and the noise floor (blue, right axis, dBFS/Hz)

	'''-------------------------------------------------------------------
	-------------------------------------------------------------------'''

	def __init__(self, feed):
		self.feed = feed
		self.fig, self.a1 = plt.subplots(figsize=(10, 5))
		self.a2 = self.a1.twinx()		# the floor's own scale: dBFS/Hz, not dB over the floor
		self.fig.canvas.manager.set_window_title('scanplot')
		self.anim = FuncAnimation(self.fig, self.draw, interval=5000, cache_frame_data=False)		# kept, or it stops
		return
	# __init__

	'''-------------------------------------------------------------------
		redraws everything from the feed's rows
	-------------------------------------------------------------------'''

	def draw(self, frame):
		band, rows = self.feed.get()
		self.a1.clear()
		self.a2.clear()
		self.a1.grid(True, alpha=0.3)
		if not rows:
			self.a1.set_title('waiting for a scan from shack...')
			return
		t = [r[0] for r in rows]
		snr = [r[1]['snr'] for r in rows]
		floor = [r[1]['floor'] for r in rows]
		lo, hi = rows[-1][1]['khz']
		l1 = self.a1.plot(t, snr, color='tab:red', lw=2, marker='.', label='median, dB over floor')
		l2 = self.a2.plot(t, floor, color='tab:blue', lw=1.5, marker='.', label='floor, dBFS/Hz')
		self.a1.set_ylabel('median signal, dB over floor', color='tab:red')
		self.a2.set_ylabel('noise floor, dBFS/Hz', color='tab:blue')
		self.a2.yaxis.set_label_position('right')		# clear() puts the twin's label back on the left
		self.a2.yaxis.tick_right()
		lines = l1 + l2
		self.a1.legend(lines, [x.get_label() for x in lines], loc='upper left')
		self.a1.set_title(f'{band}  {lo}-{hi} kHz   now: median {snr[-1]:.0f} dB, floor {floor[-1]:.1f} dBFS/Hz')
		self.a1.xaxis.set_major_formatter(mdates.DateFormatter('%H:%M'))		# local time
		self.a1.set_xlabel('local time')
		return
	# draw

# class Plot


if __name__ == '__main__':
	import os
	import sys
	import re

	try:
		app = 'scanplot'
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
