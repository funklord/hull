#!/bin/sh
# nes_roms.sh DIR -- the community's NES test ROMs check-nes holds the
# vendored core to, fetched into DIR (hull's cache) from one pinned commit
# of the nes-test-roms collection, each held to its sha256. A file already
# there and matching is kept; one that does not match is fetched again,
# and a download that does not match is removed and refused. A fixed list,
# each curl bounded in time.

set -u

dir=${1:?usage: nes_roms.sh DIR}
commit=95d8f621ae55cee0d09b91519a8989ae0e64753b
base=https://raw.githubusercontent.com/christopherpow/nes-test-roms/$commit

mkdir -p "$dir" || exit 1
status=0
while read -r sum path; do
	file=$dir/${path##*/}
	if [ -f "$file" ] && [ "$(sha256sum < "$file" | cut -d' ' -f1)" = "$sum" ]; then
		continue
	fi
	if ! curl -sfL --max-time 120 -o "$file.part" "$base/$path"; then
		echo "nes_roms: cannot fetch $path" >&2
		rm -f "$file.part"
		status=1
		continue
	fi
	if [ "$(sha256sum < "$file.part" | cut -d' ' -f1)" != "$sum" ]; then
		echo "nes_roms: $path is not the file its sha256 names; refused" >&2
		rm -f "$file.part"
		status=1
		continue
	fi
	mv "$file.part" "$file"
done <<'LIST'
f67d55fd6b3cf0bad1cc85f1df0d739c65b53e79cecb7fea8f77ec0eadab0004 other/nestest.nes
442c4dd5539c7e88b3fd73c7b732a7eadbd22b47c2cd9e58397ef147f64f6f8f other/nestest.log
589b8835deb5cbc69618dac193a3dbd675540f7f2794e2d2a92e97beb8abc3cb instr_test-v5/official_only.nes
b6762e20a285216304dfd2b5e1f192459354b23a5e48b2f5f9fb7cb0dac51243 instr_misc/instr_misc.nes
3d1bca14266f1e25b75a34ddd29c9df1ce9c6d990c8663a218f72e7861660fb0 instr_timing/instr_timing.nes
8dbab1be785585c399cf055ef02147b788ab75fd80e81cf9568a2feafc03fb7d ppu_vbl_nmi/ppu_vbl_nmi.nes
LIST
exit $status
