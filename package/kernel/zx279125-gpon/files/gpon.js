'use strict';
/* SPDX-License-Identifier: GPL-2.0-only */
'require view';
'require form';
'require fs';
'require poll';

const STATES = {
	O1: _('No signal'), O2: _('Waiting for the provider'), O3: _('Waiting, laser off or not registered'),
	O4: _('Registering'), O5: _('Registered'), O6: _('Signal lost'), O7: _('Stopped by the provider')
};

function field(text, name) {
	const m = text.match(new RegExp('^' + name + ':\\s*(.*)$', 'm'));
	return m ? m[1] : '';
}

function status() {
	return fs.read('/proc/gpon').then(text => {
		const s = field(text, 'onu_state');
		return [
			[ _('Provider link'), (STATES[s] || _('Unknown')) + ' (' + s + ')' ],
			[ _('Laser'), (field(text, 'laser').startsWith('ON') ? _('On') : _('Off')) + (/ auto=1 /.test(text) ? _(', automatic') : '') ],
			[ _('Internet data'), field(text, 'internet') ]
		];
	}).catch(() => [ [ _('Provider link'), _('Not running. Enter a serial number and save.') ] ]);
}

function draw(rows) {
	return rows.map(r => E('tr', { 'class': 'tr' }, [ E('td', { 'class': 'td left', 'width': '33%' }, r[0]), E('td', { 'class': 'td left' }, r[1]) ]));
}

/* The kernel takes the text between double quotes, so those cannot be part of it. */
function text(o, max) {
	o.rmempty = true;
	o.validate = (id, v) => (/^[\x20-\x7e]*$/.test(v) && !/["\\]/.test(v) && v.length <= max) ||
		_('At most %d plain characters, no quotes or backslashes').format(max);
	return o;
}

return view.extend({
	load: status,

	render(rows) {
		const table = E('table', { 'class': 'table' }, draw(rows));
		const m = new form.Map('gpon', _('GPON'), _('What this ONU tells your provider. Saving restarts the fibre link. The laser then stays off, unless it may go on by itself.'));
		const s = m.section(form.NamedSection, 'main', 'gpon');
		let o;

		s.tab('login', _('Provider'));
		s.tab('device', _('Device name'));

		o = s.taboption('login', form.Value, 'sn', _('GPON serial number'),
			_('4 letters and 8 digits (0-9, A-F), such as ABCD12345678. The 16 digit form also works.'));
		o.rmempty = false;
		o.placeholder = 'ABCD12345678';
		o.validate = (id, v) => /^[A-Za-z]{4}[0-9A-Fa-f]{8}$/.test(v) || /^(4[1-9A-Fa-f]|5[0-9Aa]|6[1-9A-Fa-f]|7[0-9Aa]){4}[0-9A-Fa-f]{8}$/.test(v) ||
			_('Expected 4 letters and 8 digits (0-9, A-F)');
		o.write = function(id, v) {
			if (v.length == 16)
				v = v.substr(0, 8).replace(/../g, h => String.fromCharCode(parseInt(h, 16))) + v.substr(8);
			return form.Value.prototype.write.call(this, id, v.toUpperCase());
		};

		o = text(s.taboption('login', form.Value, 'password', _('PON password'), _('Also called PLOAM password: up to 10 characters, or 20 hex digits (0-9, A-F). Leave empty if your provider gave none.')), 10);
		o.password = true;
		const plain = o.validate;
		o.validate = (id, v) => /^[0-9A-Fa-f]{20}$/.test(v) || (v.length > 10 ? _('Expected at most 10 characters or exactly 20 hex digits') : plain(id, v));

		text(s.taboption('login', form.Value, 'loid', _('LOID'), _('Login ID. Leave empty if your provider gave none.')), 24);
		o = text(s.taboption('login', form.Value, 'loid_password', _('LOID password')), 12);
		o.password = true;

		o = s.taboption('login', form.Value, 'vlan', _('Internet VLAN'), _('The VLAN your provider uses for internet, 1 to 4094. 0 passes frames unchanged.'));
		o.datatype = 'range(0,4094)';
		o.rmempty = false;

		o = s.taboption('login', form.Flag, 'auto', _('Connect by itself'),
			_('Turns the laser on at power-on and after a lost signal. Never do this with another provider\'s serial number or on a line that is not yours.'));
		o.rmempty = false;

		text(s.taboption('device', form.Value, 'equipment', _('Model')), 20).rmempty = false;
		text(s.taboption('device', form.Value, 'hwver', _('Hardware version')), 14);
		text(s.taboption('device', form.Value, 'swver', _('Software version')), 14);

		poll.add(() => status().then(r => table.replaceChildren(...draw(r))), 5);

		return m.render().then(node => {
			node.insertBefore(E('div', { 'class': 'cbi-section' }, [ E('h3', _('Status')), table ]), node.querySelector('.cbi-section, .cbi-map-section') || null);
			return node;
		});
	}
});
