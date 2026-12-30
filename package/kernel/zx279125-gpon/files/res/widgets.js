'use strict';
/*
 * Based on luci-app-xpon of github.com/AliLostInTheDark/openwrt-rtkpon (commit 6f7993010e).
 * SPDX-License-Identifier: GPL-2.0-only
 * Changed for the ZX279125: limits of the optical chip for all gauges, the distance to them, unused parts removed.
 */
'require baseclass';
'require dom';

/* Shared widgets: gauges, activation stages, panels. gpon/style.css holds their look. */

var zoneNames = { ok: _('Normal'), warn: _('Warning'), bad: _('Alarm') };

function clamp(v, lo, hi) {
	return Math.min(hi, Math.max(lo, v));
}

return baseclass.extend({
	/* Loads the stylesheet; views wait for it so that no bare page shows. */
	style: function() {
		if (document.getElementById('xpon-style'))
			return Promise.resolve();
		return new Promise(function(resolve) {
			document.head.appendChild(E('link', {
				'id': 'xpon-style', 'rel': 'stylesheet',
				/* The version keeps the browser from using the file of an older image */
				'href': L.resource('gpon/style.css') + (L.env.resource_version ? '?v=' + L.env.resource_version : ''),
				'load': resolve, 'error': resolve
			}));
		});
	},

	page: function(children) {
		return E('div', { 'class': 'xpon-page' }, children);
	},

	/* SFF-8472 power in nW to dBm; null without light. */
	dbm: function(nw) {
		var n = Number(nw);
		return Number.isFinite(n) && n > 0 ? 10 * Math.log10(n / 1e6) : null;
	},

	/* The speed of a LAN port in Mbit/s, as a colour and in words. */
	speedTone: function(speed) {
		return { 10: 'bad', 100: 'warn', 2500: 'info' }[speed] || 'ok';
	},

	speedText: function(speed) {
		return speed < 1000 ? _('%d Mbit/s').format(speed) : _('%s Gbit/s').format(speed / 1000);
	},

	panel: function(children) {
		return E('div', { 'class': 'xpon-panel' }, children);
	},

	/* A titled part of a page. @aside stands opposite the title. */
	section: function(title, children, aside) {
		return E('div', { 'class': 'xpon-section' }, [
			E('div', { 'class': 'xpon-head' }, [ E('h3', {}, title), aside ? E('span', {}, aside) : '' ]),
			this.panel(children)
		]);
	},

	/* A part that is closed until one needs it. */
	drawer: function(title, text, children) {
		return E('details', { 'class': 'xpon-panel xpon-drawer' }, [
			E('summary', {}, [ E('strong', {}, title), E('span', { 'class': 'xpon-note' }, text) ]),
			E('div', {}, children)
		]);
	},

	/* Replaces the content of @node only if it differs: this keeps the selection and the focus. */
	refresh: function(node, next) {
		if (!node.firstChild || !next.isEqualNode(node.firstChild))
			dom.content(node, next);
	},

	/*
	 * The zones of a gauge from @min to @max, as [ tone, from, to ]. Between the
	 * two values of @g.safe a reading is normal, beyond those of @g.hard it is an
	 * alarm. The levels of the module (limits) replace both when they are known.
	 */
	zones: function(g, min, max) {
		var m = g.limits, safe = m ? [ m.warnLo, m.warnHi ] : g.safe, hard = m ? [ m.alarmLo, m.alarmHi ] : g.hard;

		return [
			[ 'bad', -Infinity, hard[0] ], [ 'warn', hard[0], safe[0] ], [ 'ok', safe[0], safe[1] ],
			[ 'warn', safe[1], hard[1] ], [ 'bad', hard[1], Infinity ]
		].map(function(z) {
			return [ z[0], Math.max(min, z[1]), Math.min(max, z[2]) ];
		}).filter(function(z) { return z[1] < z[2]; });
	},

	/* Where a reading stands, as [ words, class ]. */
	level: function(g) {
		var v = g.value, tone;

		if (v == null)
			return [ g.empty, g.emptyBad ? 'xpon-bad' : 'xpon-off' ];
		/* A value on a limit is still in the better zone. */
		tone = [ 'ok', 'warn', 'bad' ].filter(function(t) {
			return this.zones(g, -Infinity, Infinity).some(function(z) { return z[0] == t && v >= z[1] && v <= z[2]; });
		}, this)[0];
		return [ zoneNames[tone], 'xpon-' + tone ];
	},

	/* How far a power is from the warning limits, in words. Below LITTLE dB (our own choice) it says so. */
	margin: function(g) {
		var LITTLE = 3, low = g.value - g.limits.warnLo, high = g.limits.warnHi - g.value;
		var db = function(n) { return n.toFixed(1); };

		if (low < 0)
			return _('%s dB below the low limit').format(db(-low));
		if (high < 0)
			return _('%s dB above the high limit').format(db(-high));
		return _('%s dB above the low limit, %s dB below the high limit').format(db(low), db(high)) +
			(g.weakText && low < LITTLE ? '. ' + g.weakText : '');
	},

	/*
	 * A reading on a ruled scale with its zones and their legend. @g as for
	 * zones(), and: value (or null), title, unit, wavelength, digits, scale
	 * min/max, the text for no reading (empty) and the source of the limits (note).
	 * margin: also say how far it is from the limits; weakText: what little reserve means.
	 */
	gauge: function(g) {
		var span = g.max - g.min, pct = function(v) { return clamp((v - g.min) / span * 100, 0, 100); };
		var v = g.value, level = this.level(g), zones = this.zones(g, g.min, g.max), ticks = [], i;
		var number = function(n) { return String(+n.toFixed(g.digits)); };

		/* Round steps; scales are chosen so that the step divides them. */
		var step = [ 0.2, 1, 2, 5, 10, 20, 25 ].filter(function(s) { return span / s <= 6; })[0];
		for (i = 0; i <= Math.round(span / step); i++)
			ticks.push(E('span', { 'style': 'left:%.2f%%'.format(i * step / span * 100) }, String(+(g.min + i * step).toFixed(1))));

		return E('div', { 'class': 'xpon-panel xpon-gauge ' + level[1] }, [
			E('div', { 'class': 'xpon-gauge-head' }, [
				E('strong', {}, g.title), g.wavelength ? E('span', { 'class': 'xpon-note' }, g.wavelength) : ''
			]),
			E('div', { 'class': 'xpon-gauge-value' }, v == null ? g.empty : [
				v.toFixed(g.digits), E('small', {}, g.unit), E('span', { 'class': 'xpon-gauge-state' }, level[0])
			]),
			g.margin ? E('p', { 'class': 'gpon-margin' }, v != null && g.limits ? this.margin(g) : '-') : '',
			E('div', { 'class': 'xpon-gauge-bar', 'role': 'img',
				   'aria-label': '%s: %s'.format(g.title, v == null ? g.empty : '%s %s, %s'.format(v.toFixed(g.digits), g.unit, level[0])) },
				zones.map(function(z) {
					return E('div', { 'class': 'xpon-zone xpon-' + z[0], 'style': 'left:%.2f%%;width:%.2f%%'.format(pct(z[1]), pct(z[2]) - pct(z[1])) });
				}).concat(v == null ? [] : E('div', { 'class': 'xpon-gauge-mark', 'style': 'left:%.2f%%'.format(pct(v)) }))),
			E('div', { 'class': 'xpon-gauge-scale' }, ticks),
			E('div', { 'class': 'xpon-gauge-legend' }, [ 'ok', 'warn', 'bad' ].filter(function(tone) {
				return g.limits && zones.some(function(z) { return z[0] == tone; });
			}).map(function(tone) {
				var ranges = zones.filter(function(z) { return z[0] == tone; }).map(function(z) {
					return z[0] != 'bad' ? _('%s to %s').format(number(z[1]), number(z[2])) :
						z[1] == g.min ? _('below %s').format(number(z[2])) : _('above %s').format(number(z[1]));
				});

				return E('span', {}, [
					E('i', { 'class': 'xpon-zone xpon-' + tone }), E('b', {}, zoneNames[tone]), ' ', '%s %s'.format(ranges.join(', '), g.unit)
				]);
			})),
			E('p', { 'class': 'xpon-note' }, g.limits ? _('Limits: thresholds of the transceiver') : g.note)
		]);
	},

	/* A number from the driver in thousandths or millionths; null without one. */
	reading: function(value, div) {
		return value == null || value === '' ? null : Number(value) / div;
	},

	/* @items: [ label, title ] pairs; stages before @current are done, and so is the last one. */
	stages: function(items, current, failed, text) {
		return E([], [
			E('div', { 'class': 'xpon-stages' }, items.map(function(item, i) {
				var cls = i < current ? ' done' : i == current ? (failed ? ' fail' : i == items.length - 1 ? ' current done' : ' current') : '';

				return E('div', { 'class': 'xpon-stage' + cls, 'title': item[1],
						  'aria-current': i == current ? 'step' : null }, [ item[0], E('span', {}, item[1]) ]);
			})),
			text ? E('p', { 'class': 'xpon-stage-text' }, [ text ]) : ''
		]);
	},

	/* A list of rows from row(). */
	rows: function(rows) {
		return E('dl', { 'class': 'xpon-rows' }, rows);
	},

	/* @value can come from the OLT, so it stays a text node. @id: to update it later. */
	row: function(title, value, text, id) {
		return E('div', { 'class': 'xpon-row' }, [
			E('dt', {}, [ title, text ? E('small', {}, text) : '' ]),
			E('dd', { 'id': id || null }, [ value ])
		]);
	}
});
