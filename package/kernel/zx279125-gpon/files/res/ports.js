'use strict';
/*
 * Based on luci-app-xpon of github.com/AliLostInTheDark/openwrt-rtkpon (commit 6f7993010e).
 * SPDX-License-Identifier: GPL-2.0-only
 * Changed for the ZX279125: one fibre port and one LAN port, no choice of connector.
 */
'require baseclass';
'require gpon.widgets as widgets';

/* The fibre port and the LAN port as sockets, with the state and the speed of each. */
var sockets = {
	fibre: '<svg viewBox="0 0 36 28" aria-hidden="true"><path class="xpon-housing" d="M1 2h34v24H1z"/><path class="xpon-cavity" d="M15.5 2h5v3H32v18H4V5h11.5z"/><path class="xpon-housing" d="M6.5 7h4v14h-4zM25.5 7h4v14h-4z"/><circle class="xpon-housing" cx="18" cy="14" r="5.2"/><circle class="xpon-ferrule" cx="18" cy="14" r="3.4"/><circle class="xpon-cavity" cx="18" cy="14" r="1.5"/></svg>',
	lan: '<svg viewBox="0 0 32 28" aria-hidden="true"><path class="xpon-housing" d="M1 2h30v24H1z"/><path class="xpon-cavity" d="M4.5 22.5h23V10h-4V7H21V4.5H11V7H8.5v3h-4z"/><path class="xpon-latch" d="M10.5 7.8h11v2h-11z"/><path class="xpon-pins" d="M8.2 22.5V18m2.2 4.5V18m2.2 4.5V18m2.2 4.5V18m2.4 4.5V18m2.2 4.5V18m2.2 4.5V18m2.2 4.5V18"/></svg>'
};

/* The short names of the speeds in Mbit/s */
var speeds = { 10: '10M', 100: '100M', 1000: '1G', 2500: '2.5G' };

/* The nominal line rates of the two standards */
var rates = {
	gpon: [ _('%s downstream').format('2.488 Gbit/s'), _('%s upstream').format('1.244 Gbit/s') ],
	epon: [ _('%s downstream').format('1.25 Gbit/s'), _('%s upstream').format('1.25 Gbit/s') ]
};

/* The modes of a port ("1000baseT-F") as speeds in Mbit/s, each once, slowest first. */
function speedsOf(modes) {
	return (modes || []).map(function(mode) { return parseInt(mode); }).filter(function(speed, i, all) {
		return speeds[speed] && all.indexOf(speed) == i;
	}).sort(function(a, b) { return a - b; });
}

/*
 * @steps: [ name, tone ] for each speed, without a tone if it is not in use.
 * @count: the statistics of the network device, as the ONU sees them.
 */
function tile(kind, socket, name, detail, tone, state, steps, count) {
	return E('div', { 'class': 'xpon-port xpon-port-' + kind }, [
		E('span', { 'class': 'xpon-jack' }, E(sockets[socket])),
		E('div', {}, [ E('strong', {}, name), E('small', { 'class': 'xpon-note' }, [ detail ]) ]),
		E('span', { 'class': 'xpon-led xpon-' + tone }, state),
		E('div', { 'class': 'xpon-speeds' }, steps.map(function(step) {
			return E('span', { 'class': step[1] ? 'xpon-' + step[1] : null }, step[0]);
		})),
		count ? E('div', { 'class': 'xpon-traffic' }, [
			E('span', {}, _('Received %s').format('%1024.1mB'.format(count.rx_bytes))),
			E('span', {}, _('Transmitted %s').format('%1024.1mB'.format(count.tx_bytes)))
		]) : ''
	]);
}

function lanTile(name, dev) {
	var known = speedsOf(dev['link-supported']), fastest = known[known.length - 1];
	var speed = dev.carrier ? parseInt(dev.speed) : 0, kind = fastest > 1000 ? 'fast' : 'gigabit';
	var tone = widgets.speedTone(speed), detail;
	var steps = known.map(function(s) { return [ speeds[s], s == speed ? tone : null ]; });

	name = name.toUpperCase();
	if (fastest)
		name += ' (%s)'.format(speeds[fastest]);

	if (!dev.carrier)
		return tile('off', 'lan', name, _('No carrier'), 'off', _('Link down'), steps, dev.statistics);
	if (!(speed > 0))
		return tile(kind, 'lan', name, '', 'ok', _('Link up'), steps, dev.statistics);

	detail = /F$/.test(dev.speed) ? _('Full duplex') : _('Half duplex');
	/* The other end says what it can do: if that is more, the cable is at fault. */
	if (speed < fastest)
		detail = speedsOf(dev['link-partner-advertising']).some(function(s) { return s > speed && s <= fastest; }) ?
			_('Below maximum speed, check the cable') : _('Limited by the link partner');
	return tile(kind, 'lan', name, detail, tone, widgets.speedText(speed), steps, dev.statistics);
}

/* @pon: detail, tone (ok, warn, bad or off) and state of the fibre port; @mode: gpon or epon. */
function tiles(pon, devices, mode) {
	var names = Object.keys(devices).filter(function(name) { return /^lan\d+$/.test(name); }).sort();

	return E('div', { 'class': 'xpon-ports' }, [
		tile(pon.tone == 'bad' ? 'off' : 'upc', 'fibre', 'PON', pon.detail, pon.tone, pon.state,
			rates[mode].map(function(rate) { return [ rate, pon.tone == 'bad' ? null : pon.tone ]; }), (devices.pon0 || {}).statistics)
	].concat(names.map(function(name) { return lanTile(name, devices[name]); })));
}

return baseclass.extend({
	tiles: tiles
});
