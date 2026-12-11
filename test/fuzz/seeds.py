"""seeds.py -- the corpora check-fuzz starts from, written into the
directory it is given: JSON a registry sends, and tar layers of each kind
the unpacker meets -- files, directories, links, whiteouts, long names in
pax and GNU form, gzip, and paths that try to leave the tree; discs and
disks for the media importer, a Rock Ridge disc among them; and, where
hull is named as the second argument, packs it writes, whole and cut."""

import gzip
import io
import os
import subprocess
import sys
import tarfile

out = sys.argv[1]
os.makedirs(os.path.join(out, "json"), exist_ok=True)
os.makedirs(os.path.join(out, "tar"), exist_ok=True)

MANIFEST = '{"schemaVersion":2,"mediaType":"a","layers":[{"digest":"sha256:ab","size":12}]}'
ARRAY = '[1,-2.5e3,true,false,null,"\\u00e9\\n","\\ud83d\\ude00"]'
for name, text in (("manifest", MANIFEST), ("array", ARRAY)):
	with open(os.path.join(out, "json", name), "w") as f:
		f.write(text)


def make(name, members, gz=False, fmt=tarfile.PAX_FORMAT, zst=False):
	data = io.BytesIO()
	archive = tarfile.open(fileobj=data, mode="w", format=fmt)
	for kind, path, extra in members:
		info = tarfile.TarInfo(path)
		if kind == "file":
			info.size = len(extra)
			info.uid, info.gid = 101, 102
			archive.addfile(info, io.BytesIO(extra))
		elif kind == "dir":
			info.type = tarfile.DIRTYPE
			info.mode = 0o755
			archive.addfile(info)
		elif kind == "symlink":
			info.type = tarfile.SYMTYPE
			info.linkname = extra
			archive.addfile(info)
		elif kind == "hardlink":
			info.type = tarfile.LNKTYPE
			info.linkname = extra
			archive.addfile(info)
	archive.close()
	raw = data.getvalue()
	with open(os.path.join(out, "tar", name), "wb") as f:
		# zstd by the program, as test/registry.py makes a zstd layer.
		if zst:
			raw = subprocess.run(["zstd", "-q", "-c"], input=raw, stdout=subprocess.PIPE,
			                     check=True).stdout
		f.write(gzip.compress(raw) if gz else raw)


PLAIN = [("dir", "etc", None), ("file", "etc/a", b"hello\n"), ("symlink", "etc/b", "a")]
make("plain", PLAIN + [("hardlink", "etc/c", "etc/a")])
WHITEOUT = [("dir", "x", None), ("file", "x/.wh.y", b""), ("file", "x/.wh..wh..opq", b"")]
make("whiteout", WHITEOUT + [("file", "x/z", b"z")])
make("long", [("file", "d/" + "n" * 150, b"long")], gz=True)
make("gnu", [("file", "g/" + "q" * 120, b"gnu")], fmt=tarfile.GNU_FORMAT)
ESCAPE = [("symlink", "up", "../.."), ("file", "up/x", b"out"), ("file", "../y", b"out")]
make("escape", ESCAPE)
make("zstd", PLAIN + WHITEOUT, zst=True)

# A disc from sector 16 on, as media_fuzz.c takes one: iso.py's.
disc = os.path.join(out, 'disc')
os.makedirs(disc, exist_ok=True)
image = os.path.join(disc, 'whole.iso')
subprocess.check_call([sys.executable, '-I', os.path.join(os.path.dirname(__file__), '..', 'iso.py'),
                       image, 'README.TXT', 'on a disc'])
with open(image, 'rb') as whole, open(os.path.join(disc, 'seed'), 'wb') as seed:
	seed.write(whole.read()[16 * 2048:])
os.unlink(image)
# The same with a Rock Ridge PX entry naming its file's owner.
subprocess.check_call([sys.executable, '-I', os.path.join(os.path.dirname(__file__), '..', 'iso.py'),
                       image, 'README.TXT', 'owned on a disc', '33', '44'])
with open(image, 'rb') as whole, open(os.path.join(disc, 'rockridge'), 'wb') as seed:
	seed.write(whole.read()[16 * 2048:])
os.unlink(image)

# A FAT12 disk of 32 sectors, whole: a file in two runs, and a directory.
fat = bytearray(32 * 512)
fat[0:3] = b'\xeb\x3c\x90'
fat[11:13] = (512).to_bytes(2, 'little')
fat[13] = 1
fat[14:16] = (1).to_bytes(2, 'little')
fat[16] = 1
fat[17:19] = (16).to_bytes(2, 'little')
fat[19:21] = (32).to_bytes(2, 'little')
fat[21] = 0xF0
fat[22:24] = (1).to_bytes(2, 'little')
fat[512:512 + 9] = bytes([0xF0, 0xFF, 0xFF, 0x04, 0xF0, 0xFF, 0xFF, 0x0F, 0x00])
root = 1024
fat[root:root + 11] = b'FILE    BIN'
fat[root + 26:root + 28] = (2).to_bytes(2, 'little')
fat[root + 28:root + 32] = (700).to_bytes(4, 'little')
fat[root + 32:root + 43] = b'DIR        '
fat[root + 43] = 0x10
fat[root + 58:root + 60] = (3).to_bytes(2, 'little')
with open(os.path.join(disc, 'fat'), 'wb') as seed:
	seed.write(fat)

# An ext2 filesystem of 64 blocks, whole, where mke2fs is: its boot block
# is free, and the 0xE2 there is media_fuzz.c's sign that it is whole.
for tool in ('/usr/sbin/mke2fs', '/sbin/mke2fs'):
	if os.path.exists(tool):
		tree = os.path.join(disc, 'tree')
		image = os.path.join(disc, 'ext')
		os.makedirs(os.path.join(tree, 'd'), exist_ok=True)
		with open(os.path.join(tree, 'd', 'f'), 'wb') as f:
			f.write(b'x' * 3000)
		subprocess.check_call([tool, '-q', '-F', '-t', 'ext2', '-b', '1024', '-N', '16', '-O',
		                       '^resize_inode', '-d', tree, image, '64'])
		# mke2fs leaves a file short of the filesystem's size, and a reader
		# that holds the size to the image would refuse it.
		with open(image, 'r+b') as f:
			f.write(b'\xe2')
			f.truncate(64 * 1024)
		os.unlink(os.path.join(tree, 'd', 'f'))
		os.rmdir(os.path.join(tree, 'd'))
		os.rmdir(tree)
		break

# A compose file and a Dockerfile, each reaching most of what
# import_fuzz.c's reader knows: services with every key it maps, flow and
# block lists, anchors' absence, interpolation with defaults, and the
# Dockerfile's ARG, multi-stage FROM, ENV forms and exec and shell forms.
imp = os.path.join(out, 'import')
os.makedirs(imp, exist_ok=True)
COMPOSE = """services:
  web:
    image: "nginx:${TAG:-alpine}"
    command: ["nginx", "-g", "daemon off;"]
    environment:
      - A=1
      - B
    ports:
      - "8080:80/tcp"
    volumes: ["./data:/data:ro"]
    depends_on: [db]
    healthcheck:
      test: ["CMD", "true"]
      interval: 5s
    profiles: [front]
  db:
    build:
      context: .
      dockerfile: Dockerfile
      args:
        V: 2
      target: run
    working_dir: /srv
    restart: on-failure
    deploy:
      resources:
        limits: {memory: 256M, cpus: '0.5'}
secrets:
  key:
    file: ./key
"""
DOCKERFILE = """ARG BASE=debian:13
FROM $BASE AS build
ENV A=1 B="two words"
WORKDIR /src
COPY --chown=1:1 . /src
RUN make && \\
    make install
FROM build AS run
USER 101
EXPOSE 80/tcp
ENTRYPOINT ["/bin/app"]
CMD --serve
"""
for name, text in (('compose', COMPOSE), ('dockerfile', DOCKERFILE)):
	with open(os.path.join(imp, name), 'w') as f:
		f.write(text)

# Two that import_fuzz.c found, kept as seeds so a regression fails at
# once: profiles: given in flow form more than once, past the eight a
# service holds; and a healthcheck interval past what a long holds.
with open(os.path.join(imp, 'profiles'), 'w') as f:
	f.write('services:\n  web:\n    image: a\n    profiles: [a, b, c, d, e]\n'
	        '    profiles: [f, g, h, i, j, k]\n')
with open(os.path.join(imp, 'interval'), 'w') as f:
	f.write('services:\n  web:\n    image: a\n    healthcheck:\n      test: ["CMD", "true"]\n'
	        '      interval: 1e30h\n')

# hull.conf as project.md writes it, for spec_fuzz.c: every ```scheme
# example, and one with each kind of token -- escapes in strings, parens
# and a `;` inside one, comments between forms.
spec = os.path.join(out, 'spec')
os.makedirs(spec, exist_ok=True)
doc = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'project.md')
with open(doc) as f:
	blocks = f.read().split('```scheme\n')[1:]
for n, block in enumerate(blocks):
	with open(os.path.join(spec, 'example%03d' % n), 'w') as f:
		f.write(block.split('```')[0])
with open(os.path.join(spec, 'kinds'), 'w') as f:
	f.write('; a comment\n(machine (source "dir:./r") ; another\n'
	        '  (env (A "x\\"y") (B "t\\tz")) (hostname "h(o)s;t")\n'
	        '  (command "/bin/sh" "-c" "echo \\"hi\\"") (key #0a1f#))\n')
# And canonical form, a manifest's and the wire's, which spec_fuzz.c
# opens every input as as well.
with open(os.path.join(spec, 'canonical'), 'wb') as f:
	f.write(b'(8:manifest(7:version1:1)(5:entry(4:path5:a/b c)(4:kind3:reg)(4:size2:12)))')

# Packs, as `hull pack` writes them, from a tree of a file, an executable
# and a directory, in a store of their own made and removed here; and one
# cut inside its index.
if len(sys.argv) > 2:
	import shutil
	import tempfile
	packs = os.path.join(out, 'pack')
	os.makedirs(packs, exist_ok=True)
	work = tempfile.mkdtemp(prefix='hull-seeds-')
	try:
		tree = os.path.join(work, 'tree')
		os.makedirs(os.path.join(tree, 'd'))
		with open(os.path.join(tree, 'a'), 'w') as f:
			f.write('hello\n')
		with open(os.path.join(tree, 'd', 'x'), 'w') as f:
			f.write('#!/bin/sh\n')
		os.chmod(os.path.join(tree, 'd', 'x'), 0o755)
		env = dict(os.environ, XDG_DATA_HOME=os.path.join(work, 'data'),
		           XDG_RUNTIME_DIR=os.path.join(work, 'run'), HULL_CORE_IDLE='1')
		os.makedirs(env['XDG_RUNTIME_DIR'], mode=0o700)
		whole = os.path.join(packs, 'whole')
		subprocess.check_call([sys.argv[2], 'pack', tree, whole], env=env, timeout=60,
		                      stdout=subprocess.DEVNULL)
		with open(whole, 'rb') as f, open(os.path.join(packs, 'cut'), 'wb') as cut:
			cut.write(f.read()[:60])
		# Collections, as `hull media import` makes them of the disc and
		# disk seeds, laid out as collection_fuzz.c reads one: media.conf,
		# layout.conf, regions.conf, the file, then each quirk run, the
		# file's and each run's name its first line, the parts apart at a
		# line of "--". It holds one file, so a collection of one file
		# under files/ is a whole seed.
		cols = os.path.join(out, 'collection')
		os.makedirs(cols, exist_ok=True)
		for seed in sorted(os.listdir(disc)):
			source = os.path.join(disc, seed)
			image = os.path.join(work, seed + '.img')
			with open(source, 'rb') as f:
				body = f.read()
			with open(image, 'wb') as f:
				if body[:1] not in (b'\xeb', b'\xe2'):
					f.write(bytes(16 * 2048))
				f.write(body)
			col = os.path.join(work, seed + '.col')
			if subprocess.call([sys.argv[2], 'media', 'import', image, col], env=env, timeout=60,
			                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
				continue
			def read(name):
				path = os.path.join(col, name)
				return open(path, 'rb').read() if os.path.exists(path) else b''
			lines = read('layout.conf').decode().splitlines()
			paths = sorted({line.split(' ')[-1] for line in lines})
			content = b'F\n'
			if len(paths) == 1 and '/' not in paths[0]:
				content = paths[0].encode() + b'\n' + read(os.path.join('files', paths[0]))
			parts = [read('media.conf'), ''.join(l + '\n' for l in lines).encode(),
			         read('regions.conf'), content]
			runs = os.path.join(col, 'quirks', 'sectors')
			for run in sorted(os.listdir(runs)) if os.path.isdir(runs) else []:
				parts.append(run.encode() + b'\n' + read(os.path.join('quirks', 'sectors', run)))
			with open(os.path.join(cols, seed), 'wb') as f:
				f.write(b'\n--\n'.join(parts))
	finally:
		shutil.rmtree(work)
