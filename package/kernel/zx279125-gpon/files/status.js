'use strict';
/*
 * SPDX-License-Identifier: GPL-2.0-only
 * The live state of the fibre link. Layout, gauges and texts follow luci-app-xpon of
 * github.com/AliLostInTheDark/openwrt-rtkpon (commit 6f7993010e).
 */
'require view';
'require poll';
'require rpc';
'require gpon.history as history';
'require gpon.ports as ports';
'require gpon.widgets as widgets';

const callStatus = rpc.declare({ object: 'gpon', method: 'status', expect: { '': {} } });

const INTERVAL = 3;
const LIVE_POINTS = 60;

/* Mbit/s of the last minutes, the newest last */
const live = { down: [], up: [], last: null };

const STAGES = [
	[ 'O1', _('Initial') ], [ 'O2', _('Standby') ], [ 'O3', _('Serial number') ], [ 'O4', _('Ranging') ], [ 'O5', _('Operation') ]
];

function text(value) {
	return value == null || value === '' ? '-' : String(value);
}

/* A reading [ value, low alarm, low warning, high warning, high alarm ] with its limits, by @unit */
function gauge(s, name, unit, options) {
	const r = (s.optics || {})[name], v = r ? r.map(unit) : [];

	return Object.assign({
		value: r && v[0] != null ? v[0] : null, empty: _('No measurement'), safe: [ -Infinity, Infinity ], hard: [ -Infinity, Infinity ],
		limits: r && v.slice(1).every(n => n != null) ? { alarmLo: v[1], warnLo: v[2], warnHi: v[3], alarmHi: v[4] } : null, note: ''
	}, options);
}

/* In the order of the graphs in gpon/history.js */
function gauges(s) {
	const rx = gauge(s, 'rx_nw', widgets.dbm, {
		title: _('Received optical power'), wavelength: '1490 nm', unit: 'dBm', digits: 2, min: -35, max: -5,
		empty: s.optics && s.optics.rx_nw ? _('Loss of signal') : _('No measurement'), emptyBad: true,
		margin: true, weakText: _('Little reserve: a dirty or bent fibre can break the link.')
	});
	const tx = gauge(s, 'tx_nw', widgets.dbm, {
		title: _('Transmitted optical power'), wavelength: '1310 nm', unit: 'dBm', digits: 2, min: -2, max: 8, empty: _('Transmitter off'), margin: true
	});
	const bias = gauge(s, 'bias_ua', v => v / 1e3, {
		title: _('Laser bias current'), unit: 'mA', digits: 1, min: 0, max: 60, empty: _('Transmitter off')
	});

	/* Without light the chip shows noise, or the last values */
	if (s.light === false || rx.value < -35)
		rx.value = null;
	if (s.laser != 'ON' || tx.value < -10)
		tx.value = bias.value = null;
	return [
		rx, tx,
		gauge(s, 'temp_mc', v => v / 1e3, { title: _('Temperature'), unit: '°C', digits: 1, min: -50, max: 100 }),
		bias,
		gauge(s, 'vcc_uv', v => v / 1e6, { title: _('Supply voltage'), unit: 'V', digits: 2, min: 2.8, max: 3.8 })
	];
}

/* The state of the line: [ words, tone, what it means ] */
function verdict(s) {
	if (!s.running)
		return [ _('Not running'), 'bad', _('The fibre driver is not loaded. Enter the serial number under Network, GPON and save.') ];
	if (s.stuck)
		return [ _('Upstream blocked'), 'bad', _('Frames for the provider no longer leave the ONU. Save the settings under Network, GPON again, or restart the ONU.') ];
	switch (s.state) {
	case 1: return [ _('Loss of signal'), 'bad', _('No usable light on the fibre. Check the fibre connector.') ];
	case 2: return [ _('Connecting'), 'warn', _('Light received. Waiting for the parameters of the provider.') ];
	case 3: return s.laser == 'ON' ?
		[ _('Connecting'), 'warn', _('The ONU answers the search of the provider. If it stays here, the provider does not know the serial number.') ] :
		[ _('Laser off'), 'warn', s.laser_why ? _('Laser stopped: %s.').format(s.laser_why) : s.laser_auto ? _('The laser starts by itself in a moment.') :
			_('Turn on "Connect by itself" under Network, GPON.') ];
	case 4: return [ _('Connecting'), 'warn', _('ONU-ID %s received. The provider measures the distance.').format(text(s.onu_id)) ];
	case 5: return s.data ?
		[ _('Online'), 'ok', _('Registered with ONU-ID %s. Internet data passes on VLAN %s.').format(text(s.onu_id), text(s.service.vlan)) ] :
		[ _('Registered, no internet data'), 'warn', _('Registered with ONU-ID %s, but: %s.').format(text(s.onu_id), text(s.why)) ];
	case 6: return [ _('Signal lost'), 'bad', _('The signal was lost for a moment. The ONU tries to find it again.') ];
	case 7: return [ _('Disabled by the provider'), 'bad', _('The provider has blocked this serial number. The laser stays off until the provider allows it again.') ];
	default: return [ _('Unknown'), 'warn', _('State %s').format(text(s.state)) ];
	}
}

function line(s) {
	const v = verdict(s), items = STAGES.slice();
	let current = s.state >= 1 && s.state <= 5 ? s.state - 1 : -1;

	if (s.state == 6 || s.state == 7) {
		items.push([ 'O' + s.state, s.state == 6 ? _('Signal lost') : _('Emergency stop') ]);
		current = items.length - 1;
	}
	return E('div', {}, [
		E('div', { 'class': 'xpon-head' }, [ E('h4', {}, _('Fibre link')), E('strong', { 'class': 'xpon-tone xpon-' + v[1] }, v[0]) ]),
		widgets.stages(items, current, s.state == 1 || s.state >= 6),
		E('p', { 'class': 'xpon-stage-text' }, [ v[2] ])
	]);
}

function sockets(s) {
	const g = gauges(s), v = verdict(s), traffic = s.traffic || {};
	const power = [ [ 'RX', g[0] ], [ 'TX', g[1] ] ].map(p => p[1].value == null ? p[1].empty : '%s %s dBm'.format(p[0], p[1].value.toFixed(2)));

	/* Both ports count as the ONU sees them: what comes in on one side goes out on the other. */
	return ports.tiles({ detail: s.running ? power.join(', ') : '', tone: v[1], state: v[0] }, {
		pon0: { statistics: { rx_bytes: traffic.down_bytes || 0, tx_bytes: traffic.up_bytes || 0 } },
		lan1: {
			carrier: s.lan.up, speed: s.lan.speed ? s.lan.speed + (s.lan.full ? 'F' : 'H') : '', 'link-supported': [ '10', '100', '1000' ],
			statistics: { rx_bytes: traffic.up_bytes || 0, tx_bytes: traffic.down_bytes || 0 }
		}
	}, 'gpon');
}

/* The rate since the last reading. Unknown after a gap or a restart of the counters. */
function measure(s) {
	const t = s.traffic || {}, prev = live.last, now = { clock: s.clock, down: t.down_bytes, up: t.up_bytes };
	const ms = prev ? now.clock - prev.clock : 0;

	live.last = now;
	for (const way of [ 'down', 'up' ]) {
		const bytes = prev ? now[way] - prev[way] : NaN;

		live[way].push(ms > 0 && ms < 30000 && bytes >= 0 ? bytes * 8 / ms / 1000 : null);
		if (live[way].length > LIVE_POINTS)
			live[way].shift();
	}
}

function spark(values, top) {
	const NS = 'http://www.w3.org/2000/svg', svg = document.createElementNS(NS, 'svg'), path = document.createElementNS(NS, 'path');
	let d = '', pen = 'M';

	values.forEach((v, i) => {
		if (v == null) {
			pen = 'M';
			return;
		}
		d += '%s%.2f %.2f'.format(pen, 100 - (values.length - 1 - i) * 100 / (LIVE_POINTS - 1), 98 - v / top * 94);
		pen = 'L';
	});
	svg.setAttribute('viewBox', '0 0 100 100');
	svg.setAttribute('preserveAspectRatio', 'none');
	svg.setAttribute('aria-hidden', 'true');
	path.setAttribute('d', d);
	svg.appendChild(path);
	return svg;
}

function traffic() {
	return E('div', { 'class': 'gpon-live' }, [ [ 'down', _('Download') ], [ 'up', _('Upload') ] ].map(w => {
		const values = live[w[0]], v = values[values.length - 1], top = Math.max(1, ...values);

		return E('div', { 'class': 'xpon-panel' }, [
			E('div', { 'class': 'xpon-gauge-head' }, [ E('strong', {}, w[1]), E('span', { 'class': 'xpon-note' }, _('Peak %s Mbit/s').format(Math.max(0, ...values).toFixed(1))) ]),
			E('div', { 'class': 'xpon-gauge-value' }, [ v == null ? '-' : v.toFixed(v < 10 ? 2 : 1), E('small', {}, 'Mbit/s') ]),
			spark(values, top)
		]);
	}));
}

/* Only the start of the serial number, so that a picture of the page can be shared. It is on the settings page. */
function identity(s) {
	const item = (name, value) => E('div', {}, [ E('dt', {}, name), E('dd', {}, [ text(value) ]) ]);

	return E('div', { 'class': 'xpon-panel xpon-strip' }, E('dl', {}, [
		item(_('Model'), s.equipment), item(_('Serial number'), s.serial && s.serial.substr(0, 4) + '\u2022'.repeat(8)), item(_('ONU-ID'), s.state >= 4 && s.state <= 5 ? s.onu_id : null),
		item(_('VLAN'), s.data ? s.service.vlan : s.wanted_vlan)
	]));
}

function details(s) {
	const b = s.bridge || {}, o = s.omci || {}, p = s.ploam || {}, e = s.errors || {}, v = s.service || {};
	const pair = (a, c) => '%s / %s'.format(text(a), text(c));

	return widgets.rows([
		widgets.row(_('Laser'), s.laser ? '%s%s'.format(s.laser == 'ON' ? _('On') : _('Off'), s.laser_auto ? _(', automatic') : '') : '-', s.laser_why ? _('Last stop: %s').format(s.laser_why) : ''),
		widgets.row(_('Link losses'), text(e.lost), _('Since the driver was loaded')),
		widgets.row(_('Bit errors (BIP)'), e.bip_on ? text(e.bip) : _('Not counted'), _('Counted only when the provider asks for it')),
		widgets.row(_('GEM port'), text(v.gem), _('The data channel of the provider')),
		widgets.row(_('Management channel (OMCI)'), s.omcc ? _('Up') : _('Down'), _('Messages received / sent: %s').format(pair(o.rx, o.tx))),
		widgets.row(_('Activation messages (PLOAM)'), pair(p.rx, p.queued), _('Received / sent')),
		widgets.row(_('Frames'), pair(b.down, b.up), _('To the LAN / to the fibre')),
		widgets.row(_('Dropped frames'), pair(b.down_dropped, b.up_dropped), _('To the LAN / to the fibre, in the driver. Losses inside the chip are not counted here.')),
		widgets.row(_('Waiting for the fibre'), text(b.waiting), _('Frames that wait for a time slot of the provider')),
		widgets.row(_('Other VLANs'), text(b.other_vlan), _('Frames from the fibre with another VLAN, not passed on'))
	]);
}

return view.extend({
	load: function() {
		return Promise.all([ callStatus(), widgets.style() ]);
	},

	render: function(data) {
		let s = data[0];
		const parts = [
			[ identity, E('div') ], [ line, E('div') ], [ sockets, E('div') ], [ traffic, E('div') ],
			[ st => E('div', { 'class': 'xpon-gauges' }, gauges(st).map(g => widgets.gauge(g))), E('div') ], [ details, E('div') ]
		], node = i => parts[i][1];
		const stale = E('p', { 'class': 'xpon-alarm-text xpon-bad', 'hidden': '' }, _('The ONU does not answer. The values below are old.'));
		const redraw = () => parts.forEach(p => widgets.refresh(p[1], p[0](s)));

		measure(s);
		redraw();
		poll.add(() => callStatus().then(next => {
			s = next;
			measure(s);
			redraw();
			stale.hidden = true;
		}).catch(() => {
			live.last = null;
			stale.hidden = false;
		}), INTERVAL);

		return widgets.page([
			E('h2', {}, _('GPON status')), stale,
			node(0), widgets.section(_('Connection'), [ node(1), node(2) ]),
			E('div', { 'class': 'xpon-section' }, [ E('div', { 'class': 'xpon-head' }, [ E('h3', {}, _('Traffic now')), E('span', {}, _('Last %d minutes').format(INTERVAL * LIVE_POINTS / 60)) ]), node(3) ]),
			E('div', { 'class': 'xpon-section' }, [ E('div', { 'class': 'xpon-head' }, E('h3', {}, _('Optical module'))), node(4) ]),
			history.section(() => gauges(s)),
			E('div', { 'class': 'xpon-section' }, widgets.drawer(_('Details'), _('Counters of the driver'), node(5)))
		]);
	},

	handleSave: null, handleSaveApply: null, handleReset: null
});
