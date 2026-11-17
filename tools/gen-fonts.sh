#!/usr/bin/env bash
# Regenerate components/espix_lvgl/fonts from pinned upstream fonts: tools/gen-fonts.sh [work-dir]
# Needs curl, unzip, tar with bzip2, node and npx; downloads are cached in work-dir and checked against the sha256s below.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
out=$root/components/espix_lvgl/fonts
work=${1:-${TMPDIR:-/tmp}/espix-gen-fonts}
conv=(npx -y lv_font_conv@1.5.3)

inter_ver=4.1
inter_url=https://github.com/rsms/inter/releases/download/v$inter_ver/Inter-$inter_ver.zip
inter_sha=9883fdd4a49d4fb66bd8177ba6625ef9a64aa45899767dde3d36aa425756b11e

dejavu_ver=2.37
dejavu_url=https://github.com/dejavu-fonts/dejavu-fonts/releases/download/version_2_37/dejavu-fonts-ttf-$dejavu_ver.tar.bz2
dejavu_sha=fa9ca4d13871dd122f61258a80d01751d603b4d3ee14095d65453b4e846e17d7

terminus_ver=4.49.3
terminus_url=https://files.ax86.net/terminus-ttf/files/$terminus_ver/terminus-ttf-$terminus_ver.zip
terminus_sha=0ead921d98d99a4590ffe6cd66dc037fc0a2ceea1c735d866ba73fe058257577

lucide_ver=1.73.0
lucide_url=https://registry.npmjs.org/lucide-static/-/lucide-static-$lucide_ver.tgz
lucide_sha=be3b73fa4fc10727c1c2c21dc11bd8d91a36012ce3aa9436eda4c2020021f4d1

# LVGL v9.6.0 is commit 80ca777e; the FontAwesome subset it builds LV_SYMBOL_* from
lvgl_ver=9.6.0
lvgl_raw=https://raw.githubusercontent.com/lvgl/lvgl/80ca777e37a2b176770726a02e07a6fb79ef0b39/scripts/generators/built_in_font
fa_woff=FontAwesome5-Solid+Brands+Regular.woff
fa_url=$lvgl_raw/FontAwesome5-Solid%2BBrands%2BRegular.woff
fa_sha=f4e42f6cd69e5dbdcccc0f2f5be136cebde0e427641e45403bf9173a92da95f4
fa_lic_url=$lvgl_raw/font_license/FontAwesome5/LICENSE.txt
fa_lic_sha=de784a808496d49f5f80dd9d1d6e9a51cff712cfbc339e7c25155631ae3cdb5d

ui_range=0x20-0x7E,0xA0-0xFF,0x2013-0x2014,0x2018-0x201D,0x2022,0x2026,0x2190-0x2193,0xD7
term_range=0x20-0x7E,0xA0-0xFF,0x2010-0x2027,0x2190-0x2195,0x2500-0x257F,0x2580-0x259F,0x25A0-0x25FF,0x2022,0x2713,0x2717
# Verbatim from LVGL's built_in_font_gen.py, so every LV_SYMBOL_* renders
lv_symbols=61441,61448,61451,61452,61452,61453,61457,61459,61461,61465,61468,61473,61478,61479,61480,61502,61507,61512,61515,61516,61517,61521,61522,61523,61524,61543,61544,61550,61552,61553,61556,61559,61560,61561,61563,61587,61589,61636,61637,61639,61641,61664,61671,61674,61683,61724,61732,61787,61931,62016,62017,62018,62019,62020,62087,62099,62212,62189,62810,63426,63650

term_px=13
term_cell_w=8
terminus_px=16
terminus_cell_w=8

icons=(
	terminal folder folder-open file file-text image music film settings info
	power rotate-ccw x minus square copy hard-drive house arrow-up arrow-left
	chevron-right chevron-left chevron-down chevron-up play pause skip-back
	volume-1 volume-2 volume-x bluetooth wifi network monitor speaker refresh-cw
	gamepad-2 sparkles app-window search check download usb cpu circle-alert
	trash-2 maximize-2 minimize-2
)
icons_48=(terminal folder settings hard-drive gamepad-2 sparkles app-window)

# Reads font files and lucide's map; never executes anything from the downloads
fonttool=$(cat <<'EOF'
'use strict';
const fs = require('node:fs');

function cmap(path) {
  const b = fs.readFileSync(path);
  let table = -1;
  for (let i = 0, n = b.readUInt16BE(4); i < n; i++) {
    const r = 12 + i * 16;
    if (b.toString('latin1', r, r + 4) === 'cmap') table = b.readUInt32BE(r + 8);
  }
  if (table < 0) throw new Error(`${path}: no cmap table`);
  const subs = {};
  for (let i = 0, n = b.readUInt16BE(table + 2); i < n; i++) {
    const r = table + 4 + i * 8, off = table + b.readUInt32BE(r + 4);
    subs[`${b.readUInt16BE(r)}/${b.readUInt16BE(r + 2)}/${b.readUInt16BE(off)}`] = off;
  }
  const f12 = subs['3/10/12'] ?? subs['0/4/12'] ?? subs['0/6/12'];
  if (f12 !== undefined) {
    const groups = [];
    for (let i = 0, n = b.readUInt32BE(f12 + 12); i < n; i++) {
      const g = f12 + 16 + i * 12;
      groups.push([b.readUInt32BE(g), b.readUInt32BE(g + 4), b.readUInt32BE(g + 8)]);
    }
    return cp => groups.some(([s, e, g]) => cp >= s && cp <= e && g + cp - s !== 0);
  }
  const f4 = subs['3/1/4'] ?? subs['0/3/4'] ?? subs['0/4/4'] ?? subs['0/1/4'];
  if (f4 === undefined) throw new Error(`${path}: no unicode cmap`);
  const seg = b.readUInt16BE(f4 + 6) / 2;
  const endA = f4 + 14, startA = endA + seg * 2 + 2, deltaA = startA + seg * 2, roA = deltaA + seg * 2;
  return cp => {
    if (cp > 0xffff) return false;
    for (let i = 0; i < seg; i++) {
      if (cp > b.readUInt16BE(endA + i * 2)) continue;
      const start = b.readUInt16BE(startA + i * 2);
      if (cp < start) return false;
      const delta = b.readUInt16BE(deltaA + i * 2), ro = b.readUInt16BE(roA + i * 2);
      if (ro === 0) return ((cp + delta) & 0xffff) !== 0;
      const g = b.readUInt16BE(roA + i * 2 + ro + (cp - start) * 2);
      return g !== 0 && ((g + delta) & 0xffff) !== 0;
    }
    return false;
  };
}

const hex = c => '0x' + c.toString(16).toUpperCase();

function ranges(cps) {
  const runs = [];
  for (const c of [...new Set(cps)].sort((x, y) => x - y)) {
    const last = runs[runs.length - 1];
    if (last && c === last[1] + 1) last[1] = c; else runs.push([c, c]);
  }
  return runs.map(([a, z]) => a === z ? hex(a) : `${hex(a)}-${hex(z)}`).join(',');
}

function icons(ttf, info, names) {
  const has = cmap(ttf), map = JSON.parse(fs.readFileSync(info, 'utf8'));
  return names.map(n => {
    if (!Object.hasOwn(map, n)) throw new Error(`icon "${n}" is not in ${info}`);
    const cp = parseInt(String(map[n].encodedCode).replace(/^\\+/, ''), 16);
    if (!(cp >= 0xe000 && cp <= 0xf8ff) || !has(cp)) throw new Error(`icon "${n}" (${hex(cp)}) is not in ${ttf}`);
    return [n, cp];
  });
}

function glyphs(c) {
  const s = fs.readFileSync(c, 'utf8');
  const adv = [...s.matchAll(/\.adv_w = (\d+), \.box_w/g)].slice(1).map(m => Number(m[1]));
  const bitmap = s.match(/glyph_bitmap\[\] = \{([\s\S]*?)\};/)[1].replace(/\/\*[\s\S]*?\*\//g, '');
  return { adv, bytes: (bitmap.match(/0x[0-9a-f]+/gi) || []).length, line: Number(s.match(/\.line_height = (\d+)/)[1]) };
}

const [cmd, ...a] = process.argv.slice(1);
if (cmd === 'present') {
  const has = cmap(a[0]), want = a[1].split(',').flatMap(p => {
    const [lo, hi = lo] = p.split('-').map(Number);
    return Array.from({ length: hi - lo + 1 }, (_, i) => lo + i);
  });
  const missing = [...new Set(want.filter(c => !has(c)))];
  if (missing.length) process.stderr.write(`${a[0].split('/').pop()}: skipping ${missing.length} missing: ${missing.map(hex).join(' ')}\n`);
  console.log(ranges(want.filter(has)));
} else if (cmd === 'icons') {
  console.log(ranges(icons(a[0], a[1], a.slice(2)).map(([, cp]) => cp)));
} else if (cmd === 'header') {
  const big = new Set(a[2].split(','));
  for (const [n, cp] of icons(a[0], a[1], a.slice(3))) {
    const utf8 = [...Buffer.from(String.fromCodePoint(cp))].map(x => '\\x' + x.toString(16).toUpperCase()).join('');
    const note = big.has(n) ? ', also 48 px' : '';
    console.log(`#define ESPIX_ICON_${n.toUpperCase().replace(/-/g, '_')} "${utf8}" /* U+${cp.toString(16).toUpperCase()}${note} */`);
  }
} else if (cmd === 'cell') {
  // Prints the line height after checking every glyph advances by exactly the cell width
  const g = glyphs(a[0]), bad = g.adv.filter(v => ((v + 8) >> 4) !== Number(a[1]));
  if (bad.length) throw new Error(`${a[0]}: ${bad.length} glyphs do not advance ${a[1]} px`);
  console.log(g.line);
} else if (cmd === 'summary') {
  for (const c of a) {
    const g = glyphs(c), adv = [...new Set(g.adv.map(v => (v + 8) >> 4))];
    console.log(`${c.split('/').pop()}: ${g.adv.length} glyphs, ${g.bytes} bitmap bytes, line height ${g.line}` +
      (adv.length === 1 ? `, advance ${adv[0]}` : ''));
  }
} else {
  throw new Error(`unknown command ${cmd}`);
}
EOF
)
ft() { node -e "$fonttool" "$@"; }

sha256() {
	if command -v sha256sum >/dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1
}

fetch() {
	local f=$work/dl/$1 got
	[ -f "$f" ] && [ "$(sha256 "$f")" = "$3" ] && return
	curl -sSfL -o "$f.part" "$2"
	got=$(sha256 "$f.part")
	if [ "$got" != "$3" ]; then
		rm -f "$f.part"
		echo "$1: sha256 $got, expected $3" >&2
		exit 1
	fi
	mv "$f.part" "$f"
}

# Bare file names and cwd keep work-dir paths out of the "Opts:" line lv_font_conv writes
gen() {
	local name=$1
	shift
	(cd "$work/fonts" && "${conv[@]}" --format lvgl --no-compress --lv-include lvgl.h --lv-font-name "$name" -o "$name.c" "$@")
	mv "$work/fonts/$name.c" "$out/$name.c"
}

mkdir -p "$work/dl"
fetch "Inter-$inter_ver.zip" "$inter_url" "$inter_sha"
fetch "dejavu-fonts-ttf-$dejavu_ver.tar.bz2" "$dejavu_url" "$dejavu_sha"
fetch "terminus-ttf-$terminus_ver.zip" "$terminus_url" "$terminus_sha"
fetch "lucide-static-$lucide_ver.tgz" "$lucide_url" "$lucide_sha"
fetch "$fa_woff" "$fa_url" "$fa_sha"
fetch FontAwesome5-LICENSE.txt "$fa_lic_url" "$fa_lic_sha"

src=$work/src
fonts=$work/fonts
rm -rf "$src" "$fonts"
mkdir -p "$src/inter" "$src/dejavu" "$src/terminus" "$src/lucide" "$fonts"
unzip -q "$work/dl/Inter-$inter_ver.zip" LICENSE.txt extras/ttf/Inter-Regular.ttf extras/ttf/Inter-SemiBold.ttf -d "$src/inter"
dv=dejavu-fonts-ttf-$dejavu_ver
tar -xjf "$work/dl/$dv.tar.bz2" -C "$src/dejavu" "$dv/LICENSE" "$dv/ttf/DejaVuSansMono.ttf" "$dv/ttf/DejaVuSansMono-Bold.ttf"
tt=terminus-ttf-$terminus_ver
unzip -q "$work/dl/$tt.zip" "$tt/COPYING" "$tt/TerminusTTF-$terminus_ver.ttf" "$tt/TerminusTTF-Bold-$terminus_ver.ttf" -d "$src/terminus"
tar -xzf "$work/dl/lucide-static-$lucide_ver.tgz" -C "$src/lucide" package/LICENSE package/font/lucide.ttf package/font/info.json

cp "$src/inter/extras/ttf/Inter-Regular.ttf" "$src/inter/extras/ttf/Inter-SemiBold.ttf" \
	"$src/dejavu/$dv/ttf/DejaVuSansMono.ttf" "$src/dejavu/$dv/ttf/DejaVuSansMono-Bold.ttf" \
	"$src/terminus/$tt/TerminusTTF-$terminus_ver.ttf" "$src/terminus/$tt/TerminusTTF-Bold-$terminus_ver.ttf" \
	"$src/lucide/package/font/lucide.ttf" "$work/dl/$fa_woff" "$fonts/"
lucide_map=$src/lucide/package/font/info.json

mkdir -p "$out/licenses"
rm -f "$out"/espix_font_*.c
cp "$src/inter/LICENSE.txt" "$out/licenses/inter.txt"
cp "$src/dejavu/$dv/LICENSE" "$out/licenses/dejavu.txt"
cp "$src/terminus/$tt/COPYING" "$out/licenses/terminus.txt"
cp "$src/lucide/package/LICENSE" "$out/licenses/lucide.txt"
cp "$work/dl/FontAwesome5-LICENSE.txt" "$out/licenses/fontawesome.txt"

ui_r=$(ft present "$fonts/Inter-Regular.ttf" "$ui_range")
for px in 12 14 16 20; do
	gen "espix_font_ui_$px" --bpp 4 --size "$px" --force-fast-kern-format \
		--font Inter-Regular.ttf -r "$ui_r" --font "$fa_woff" -r "$lv_symbols"
done
ui_b=$(ft present "$fonts/Inter-SemiBold.ttf" "$ui_range")
for px in 14 16; do
	gen "espix_font_ui_bold_$px" --bpp 4 --size "$px" --force-fast-kern-format --font Inter-SemiBold.ttf -r "$ui_b"
done

for v in "" _bold; do
	f=DejaVuSansMono${v:+-Bold}.ttf
	r=$(ft present "$fonts/$f" "$term_range")
	gen "espix_font_term$v" --bpp 4 --size $term_px --no-kerning --font "$f" -r "$r"
done
# Terminus' embedded 16 px strike renders identically at 1, 2 and 4 bpp
for v in "" _bold; do
	f=TerminusTTF${v:+-Bold}-$terminus_ver.ttf
	r=$(ft present "$fonts/$f" "$term_range")
	gen "espix_font_term_terminus$v" --bpp 1 --size $terminus_px --no-kerning --font "$f" -r "$r"
done

all_icons=$(ft icons "$fonts/lucide.ttf" "$lucide_map" "${icons[@]}")
big_icons=$(ft icons "$fonts/lucide.ttf" "$lucide_map" "${icons_48[@]}")
gen espix_font_icons_16 --bpp 4 --size 16 --no-kerning --font lucide.ttf -r "$all_icons"
gen espix_font_icons_24 --bpp 4 --size 24 --no-kerning --font lucide.ttf -r "$all_icons"
gen espix_font_icons_48 --bpp 4 --size 48 --no-kerning --font lucide.ttf -r "$big_icons"

term_h=$(ft cell "$out/espix_font_term.c" $term_cell_w)
term_bold_h=$(ft cell "$out/espix_font_term_bold.c" $term_cell_w)
[ "$term_bold_h" -gt "$term_h" ] && term_h=$term_bold_h
terminus_h=$(ft cell "$out/espix_font_term_terminus.c" $terminus_cell_w)
terminus_bold_h=$(ft cell "$out/espix_font_term_terminus_bold.c" $terminus_cell_w)
[ "$terminus_bold_h" -gt "$terminus_h" ] && terminus_h=$terminus_bold_h

{
	echo "/* Generated by tools/gen-fonts.sh from lucide-static $lucide_ver; do not edit. */"
	echo '#pragma once'
	echo
	echo '/* UTF-8 strings for the espix_font_icons_16/_24 glyphs; those marked "also 48 px" are in espix_font_icons_48 */'
	ft header "$fonts/lucide.ttf" "$lucide_map" "$(IFS=,; echo "${icons_48[*]}")" "${icons[@]}"
} >"$out/espix_icons.h"

cat >"$out/espix_fonts.h" <<EOF
/* Generated by tools/gen-fonts.sh; do not edit. */
#pragma once

#include "lvgl.h"

/* UI: Inter $inter_ver Regular with LVGL's LV_SYMBOL_* glyphs merged in */
LV_FONT_DECLARE(espix_font_ui_12)
LV_FONT_DECLARE(espix_font_ui_14)
LV_FONT_DECLARE(espix_font_ui_16)
LV_FONT_DECLARE(espix_font_ui_20)

/* UI bold: Inter $inter_ver SemiBold, without LV_SYMBOL_* glyphs */
LV_FONT_DECLARE(espix_font_ui_bold_14)
LV_FONT_DECLARE(espix_font_ui_bold_16)

/* Terminal: DejaVu Sans Mono $dejavu_ver at $term_px px */
LV_FONT_DECLARE(espix_font_term)
LV_FONT_DECLARE(espix_font_term_bold)

/* Terminal alternative: Terminus TTF $terminus_ver at $terminus_px px, 1 bpp */
LV_FONT_DECLARE(espix_font_term_terminus)
LV_FONT_DECLARE(espix_font_term_terminus_bold)

/* Icons: Lucide $lucide_ver; glyph strings are in espix_icons.h */
LV_FONT_DECLARE(espix_font_icons_16)
LV_FONT_DECLARE(espix_font_icons_24)
LV_FONT_DECLARE(espix_font_icons_48)

/* Cell size in pixels of espix_font_term and espix_font_term_bold */
#define ESPIX_TERM_CELL_W $term_cell_w
#define ESPIX_TERM_CELL_H $term_h

/* Cell size in pixels of espix_font_term_terminus and espix_font_term_terminus_bold */
#define ESPIX_TERM_TERMINUS_CELL_W $terminus_cell_w
#define ESPIX_TERM_TERMINUS_CELL_H $terminus_h
EOF

cat >"$out/LICENSES.md" <<EOF
# Font licences

The \`.c\` and \`.h\` files here are generated by \`tools/gen-fonts.sh\` with lv_font_conv 1.5.3 from the upstream fonts below; each licence text is in \`licenses/\`.

| Font | Used for | Upstream | Licence | Text |
| --- | --- | --- | --- | --- |
| Inter $inter_ver (Regular, SemiBold) | \`espix_font_ui_*\` | <https://github.com/rsms/inter>, release asset \`Inter-$inter_ver.zip\` | SIL OFL 1.1 | [inter.txt](licenses/inter.txt) |
| Font Awesome 5 Free (LVGL's \`$fa_woff\` subset) | LV_SYMBOL_* glyphs in \`espix_font_ui_12\`..\`_20\` | <https://github.com/lvgl/lvgl> v$lvgl_ver, \`scripts/generators/built_in_font/\` | Font: SIL OFL 1.1; icons: CC BY 4.0 | [fontawesome.txt](licenses/fontawesome.txt) |
| DejaVu Sans Mono $dejavu_ver (Book, Bold) | \`espix_font_term\`, \`espix_font_term_bold\` | <https://github.com/dejavu-fonts/dejavu-fonts>, release asset \`dejavu-fonts-ttf-$dejavu_ver.tar.bz2\` | Bitstream Vera Fonts licence with DejaVu changes in the public domain; Arev glyphs under the Arev Fonts licence | [dejavu.txt](licenses/dejavu.txt) |
| Terminus TTF $terminus_ver (Regular, Bold) | \`espix_font_term_terminus\`, \`espix_font_term_terminus_bold\` | <https://files.ax86.net/terminus-ttf/>, \`terminus-ttf-$terminus_ver.zip\` | SIL OFL 1.1, Reserved Font Names "Terminus Font" and "Terminus (TTF)" | [terminus.txt](licenses/terminus.txt) |
| Lucide $lucide_ver | \`espix_font_icons_*\`, \`espix_icons.h\` | <https://github.com/lucide-icons/lucide>, npm package \`lucide-static@$lucide_ver\` (\`font/lucide.ttf\`) | ISC; icons derived from Feather are MIT | [lucide.txt](licenses/lucide.txt) |
EOF

ft summary "$out"/espix_font_*.c
python3 "$root/tools/gen-console-font.py"
