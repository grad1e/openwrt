# SPDX-License-Identifier: GPL-2.0-only
# Factory records of the stock firmware, read only: from byte 268 of "params", each
# ID, state (0xffff = current, else replaced), check value, length (16 bit, little endian),
# data, padded to 4 bytes. ID + length + data bytes + check value = 0 (16 bit).

zx_params() {
	local mtd
	mtd=$(sed -n 's/^\(mtd[0-9]*\):.*"params"$/\1/p' /proc/mtd)
	[ -n "$mtd" ] && dd if=/dev/${mtd}ro bs=4 skip=67 count=4096 2>/dev/null
}

# one line per record with a right check value: ID, state (1 = current), data in hex
zx_factory_records() {
	zx_params | hexdump -v -e '1/1 "%u\n"' | awk '
		function done() {
			if ((id + len + check + sum) % 65536 == 0) printf "%x %d %s\n", id, state == 65535, data
			n = 0
		}
		n < 8 {
			h[n++] = $1
			if (n < 8) next
			id = h[0] + h[1] * 256; state = h[2] + h[3] * 256; check = h[4] + h[5] * 256; len = h[6] + h[7] * 256
			if (id == 65535 && state == 65535) exit
			sum = 0; data = ""; end = 8 + int((len + 3) / 4) * 4
			if (n == end) done()
			next
		}
		{
			if (n - 8 < len) { sum += $1; data = data sprintf("%02x", $1) }
			if (++n == end) done()
		}'
}

# zx_factory_mac ID: prints the current MAC address stored under that ID, or nothing
zx_factory_mac() {
	zx_factory_records | awk -v id="$(printf %x $(($1)))" '
		$1 == id && $2 && length($3) == 12 { m = $3 }
		END {
			# not empty, not a group address
			if (m == "" || m == "000000000000" || substr(m, 2, 1) ~ /[13579bdf]/) exit
			gsub(/../, "&:", m); print substr(m, 1, 17)
		}'
}

# Prints the GPON serial number, 4 letters and 8 digits, or nothing. Record 0x880 is the vendor
# and 0x881 the digits, both as text. A serial set by hand replaces the factory one, but the
# old record stays: it is the one that ends like MAC1. Without such a record: the one in use.
zx_factory_sn() {
	zx_factory_records | awk '
		function text(x,  i, s) {
			for (i = 1; i < length(x); i += 2)
				s = s sprintf("%c", (index(D, substr(x, i, 1)) - 1) * 16 + index(D, substr(x, i + 1, 1)) - 1)
			return toupper(s)
		}
		BEGIN { D = "0123456789abcdef" }
		$1 == "100" && $2 && length($3) == 12 { mac = toupper(substr($3, 7)) }
		$1 == "880" && length($3) == 8 { v = text($3); if ($2) curv = v }
		$1 == "881" && length($3) == 16 { s = text($3); all[++n] = v s; if ($2) curs = s }
		END {
			for (i = 1; i <= n; i++) if (mac != "" && substr(all[i], 7) == mac) sn = all[i]
			if (sn == "") sn = curv curs
			if (sn ~ /^[A-Z][A-Z][A-Z][A-Z][0-9A-F]+$/ && length(sn) == 12) print sn
		}'
}
