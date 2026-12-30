'use strict';
/* SPDX-License-Identifier: GPL-2.0-only */

/*
 * The last 24 hours of the line, for the graphs in LuCI: the optics, the traffic and
 * the bit errors in steps of five minutes, and each change of the fibre and LAN link.
 * In memory only: a restart clears it. Times are those of the monotonic clock.
 *
 * Based on xpon/history.uc of github.com/AliLostInTheDark/openwrt-rtkpon (commit
 * 6f7993010e), GPL-2.0-only. Changed for the ZX279125: links and counters come from
 * the caller, no copy on the tmpfs.
 */

const DAY = 24 * 60 * 60;
const STEP = 5 * 60;

/* For each port, so that a bad LAN cable cannot push out the drops of the fibre. */
const MAX_CHANGES = 64;

/* A sample is the time, the worst of these readings, and the increase of the counters. */
const OPTICS = [
	[ 'rx_nw', min ], [ 'temp_mc', max ], [ 'tx_nw', min ], [ 'bias_ua', max ], [ 'vcc_uv', min ]
];
const FIRST_COUNTER = 1 + length(OPTICS);

function open() {
	let samples = [], changes = {}, ports = {}, totals = [];

	/* @state: up, speed, light, and drops: how often the link was lost since the last call */
	let link = (now, port, state) => {
		let prev = ports[port];

		ports[port] = { up: state.up, speed: state.speed };
		if (prev && prev.up == state.up && prev.speed == state.speed && !state.drops)
			return;

		let change = { time: now, up: state.up, speed: state.speed };

		if (prev)
			change.drops = state.drops;
		if (!state.up && state.light != null)
			change.light = state.light;

		let list = changes[port] ??= [];

		push(list, change);
		/* The change before the 24 hours tells the state at their start. */
		while (length(list) > MAX_CHANGES || (length(list) > 1 && list[1].time < now - DAY))
			shift(list);
	};

	/* @optics: the readings by name, @counters: bytes received and sent, bit errors (null: not counted) */
	let sample = (now, optics, counters) => {
		let start = now - now % STEP, last = samples[-1];

		if (last?.[0] != start) {
			last = [ start ];
			push(samples, last);
		}
		for (let i, reading in OPTICS) {
			let value = optics[reading[0]];

			if (value)
				last[1 + i] = last[1 + i] ? reading[1](last[1 + i], value) : value;
		}
		/* A counter that went back has started again from 0. */
		for (let i, total in counters) {
			let prev = totals[i], n = FIRST_COUNTER + i;

			if (total != null && prev != null)
				last[n] = (last[n] ?? 0) + (total < prev ? total : total - prev);
		}
		totals = counters;
		while (samples[0][0] < now - DAY)
			shift(samples);
	};

	/* @boot: the real time at which the monotonic clock was 0. */
	let report = (now, boot) => {
		let out = {};

		for (let port, list in changes)
			out[port] = map(list, (c) => ({ ...c, time: boot + c.time }));

		return {
			now: boot + now,
			step: STEP,
			samples: map(samples, (s) => [ boot + s[0], ...slice(s, 1) ]),
			changes: out
		};
	};

	return { link, sample, report };
}

return { open };
