'use strict';
/* SPDX-License-Identifier: GPL-2.0-only */

/* The state of the fibre link for the status page, and its record of the last 24 hours. Reads only. */

import { readfile } from 'fs';
import { cursor } from 'uci';
import { interval } from 'uloop';

const PROC = getenv('GPON_PROC') ?? '/proc';	/* another folder for tests */
const LAN = `${getenv('GPON_NET') ?? '/sys/class/net'}/eth0`;
const history = require('gpon.history').open();

/* "name:   text" lines as an object */
function fields(raw) {
	let out = {};

	for (let line in split(raw ?? '', '\n')) {
		let m = match(line, /^([a-z_]+): +(.*)$/);

		if (m)
			out[m[1]] ??= m[2];
	}
	return out;
}

/* The numbers in "a=1 b=2 text=x" */
function numbers(text) {
	let out = {};

	for (let word in split(text ?? '', ' ')) {
		let m = match(word, /^([a-z_]+)=([0-9]+)$/);

		if (m)
			out[m[1]] = +m[2];
	}
	return out;
}

/* Each reading as [ value, low alarm, low warning, high warning, high alarm ] */
function optics() {
	let out = {};

	for (let line in split(readfile(`${PROC}/gpon_optics`) ?? '', '\n')) {
		let m = match(line, /^([a-z_]+)=([-0-9 ]+)$/);

		if (m && m[1] != 'error')
			out[m[1]] = map(split(m[2], ' '), (n) => +n);
	}
	return out;
}

function lan() {
	let read = (name) => int(trim(readfile(`${LAN}/${name}`) ?? '')) || 0;
	let up = read('carrier') == 1;

	return { up, speed: up ? max(read('speed'), 0) : 0, full: trim(readfile(`${LAN}/duplex`) ?? '') == 'full', changes: read('carrier_changes') };
}

function pon(f) {
	let fibre = numbers(f.fiber), state = +substr(f.onu_state ?? 'O0', 1), data = match(f.internet ?? '', /^on /) != null;

	return {
		state, data, light: length(f.fiber) ? !fibre.los : null, lof: !!fibre.lof,
		up: state == 5 && data, lost: numbers(f.link).lost ?? 0
	};
}

function status() {
	let f = fields(readfile(`${PROC}/gpon`)), c = cursor(), clk = clock(true);
	let out = {
		running: length(f) > 0, clock: clk[0] * 1000 + int(clk[1] / 1000000),
		serial: c.get('gpon', 'main', 'sn'), equipment: c.get('gpon', 'main', 'equipment'), wanted_vlan: +c.get('gpon', 'main', 'vlan'),
		lan: lan()
	};

	if (!out.running)
		return out;
	let p = pon(f), laser = split(f.laser ?? '', ' ')[0], why = match(f.laser ?? '', /last_stop=(.*)$/)?.[1];

	return {
		...out, ...p, onu_id: +f.onu_id, laser, laser_auto: numbers(f.laser).auto == 1, laser_starts: numbers(f.laser).starts,
		laser_why: why == '-' ? null : why, omcc: substr(f.omcc ?? '', 0, 2) == 'up',
		service: numbers(f.internet), why: p.data ? null : replace(f.internet ?? '', /^off, /, ''),
		ploam: numbers(f.ploam), omci: numbers(f.omci), bridge: numbers(f.bridge), stuck: match(f.bridge ?? '', / NOW$/) != null,
		traffic: numbers(f.traffic), errors: numbers(f.link), optics: optics()
	};
}

let seen = {};

function watch() {
	let now = clock(true)[0], p = pon(fields(readfile(`${PROC}/gpon`))), l = lan();
	let lost = p.lost - (seen.lost ?? p.lost), moved = l.changes - (seen.changes ?? l.changes);

	/* Loaded again: its count started again from 0. */
	if (lost < 0)
		lost = 1;
	if (seen.up && !p.up)
		lost = max(lost, 1);
	history.link(now, 'pon0', { up: p.up, speed: 0, light: p.light, drops: lost });
	/* The kernel counts each change; an even number with the same state is a drop between two calls. */
	history.link(now, 'lan1', { up: l.up, speed: l.speed, drops: (moved + (seen.lan ? 1 : 0)) >> 1 });
	seen = { lost: p.lost, changes: l.changes, up: p.up, lan: l.up };
}

function sample() {
	let f = fields(readfile(`${PROC}/gpon`)), t = numbers(f.traffic), e = numbers(f.link), o = optics();

	for (let name in o)
		o[name] = o[name][0];
	history.sample(clock(true)[0], o, [ t.down_bytes, t.up_bytes, e.bip_on ? e.bip : null ]);
}

const methods = {
	status: { call: status },
	history: {
		call: function() {
			let now = clock(true)[0];

			return history.report(now, time() - now);
		}
	}
};

watch();
sample();
const watch_poll = interval(2000, watch);
const sample_poll = interval(60000, sample);

return { gpon: methods };
