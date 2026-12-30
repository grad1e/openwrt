#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Remove LuCI menu entries whose page is not in the image."""
import glob, json, os, sys
root = sys.argv[1]
views = root + '/www/luci-static/resources/view/'
for f in glob.glob(root + '/usr/share/luci/menu.d/*.json'):
    menu = json.load(open(f))
    out = {k: v for k, v in menu.items()
           if v.get('action', {}).get('type') != 'view' or os.path.exists(views + v['action']['path'] + '.js')}
    # drop parents that only pointed to removed children
    keep = {k: v for k, v in out.items()
            if v.get('action', {}).get('type') not in ('firstchild', 'alias') or
            not any(m.startswith(k + '/') for m in menu) or any(m.startswith(k + '/') for m in out)}
    json.dump(keep, open(f, 'w'), separators=(',', ':'))
