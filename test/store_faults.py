#!/usr/bin/env python3
"""store_faults.py -- what a stranger hands the store, for
test/store_fault_test.sh: image archives, tars and a registry's answers
that are not what they should be.

    store_faults.py archive CASE OUT      docker save's form, by `hull load`
    store_faults.py tar CASE OUT          a tree's tar, by `hull commit --tar`
    store_faults.py grow FILE GO          FILE made and written to, a little at
                                          a time, until GO is gone
    store_faults.py serve CASE DIR        a registry on the loopback in plain
                                          HTTP, its port in DIR/port, one
                                          image made as CASE says
"""

import hashlib
import http.server
import io
import json
import os
import platform
import sys
import tarfile
import time

ARCH = {"x86_64": "amd64", "aarch64": "arm64"}.get(platform.machine(), platform.machine())


def sha(data):
	return hashlib.sha256(data).hexdigest()


def header(name, size=0, kind=b"0", mode=0o644, magic=b"ustar\x0000", prefix=b"", uid=b"0000000",
           size_field=None, link=b""):
	"""A tar header, each field as it is given."""
	block = bytearray(512)
	block[0:len(name)] = name
	block[100:107] = b"%07o" % mode
	block[108:108 + len(uid)] = uid
	block[116:123] = b"0000000"
	field = size_field if size_field is not None else b"%011o" % size
	block[124:124 + len(field)] = field
	block[136:147] = b"00000000000"
	block[156:157] = kind
	block[157:157 + len(link)] = link
	block[257:257 + len(magic)] = magic
	block[345:345 + len(prefix)] = prefix
	block[148:156] = b" " * 8
	block[148:155] = b"%06o\0" % sum(block)
	return bytes(block)


def member(name, data=b"", **given):
	return header(name, len(data), **given) + data + b"\0" * (-len(data) % 512)


END = b"\0" * 1024


def pax(records):
	return member(b"pax", records, kind=b"x")


def record(key, value):
	body = b" " + key + b"=" + value + b"\n"
	n = len(body) + 1
	while len(b"%d" % n) + len(body) != n:
		n = len(b"%d" % n) + len(body)
	return b"%d" % n + body


# The third record's length, 2^64 - 6, ends it at the first's end: a reader
# that adds without looking goes back there, for ever.
BACKWARDS = b"6 a=b\n6 a=b\n18446744073709551610 c=d\n"


def layers_of(case):
	if case == "whiteout-up":
		return [member(b"kept", b"kept\n") + member(b".wh...") + END]
	if case == "whiteout-self":
		return [member(b"d/", kind=b"5", mode=0o755) + member(b"d/kept", b"kept\n") + END,
		        member(b"d/.wh..") + END]
	if case == "no-mode":
		block = bytearray(header(b"f"))
		block[100:108] = b"rw-r--r-"
		block[148:156] = b" " * 8
		block[148:155] = b"%06o\0" % sum(block)
		return [bytes(block) + END]
	if case == "pax-backwards":
		return [pax(BACKWARDS) + member(b"f", b"f\n") + END]
	if case == "gnu-times":
		return [member(b"etc/", kind=b"5", mode=0o755) +
		        member(b"etc/passwd", b"root\n", magic=b"ustar  \0",
		               prefix=b"14712345670\x0014712345671\0") + END]
	if case == "through-symlink":
		return [member(b"usr/", kind=b"5", mode=0o755) + member(b"usr/lib/", kind=b"5", mode=0o755) +
		        member(b"lib", kind=b"2", link=b"usr/lib") + END,
		        member(b"lib/theirs", b"theirs\n", uid=b"0000145") +
		        member(b"lib/sub/", kind=b"5", mode=0o750, uid=b"0000145") + END]
	if case == "many-owned":
		return [b"".join(header(b"d%03d/f%d" % (i % 200, i), uid=b"0001750") for i in range(60000)) + END]
	if case == "deep":
		return [pax(record(b"path", b"d/" * 1500 + b"f")) + member(b"f", b"deep\n") + END]
	if case == "unreadable":
		return [member(b"shadow", b"secret\n", mode=0) + member(b"d/", kind=b"5", mode=0) +
		        member(b"d/in", b"in\n") + member(b"opened", b"closed\n", mode=0) + END,
		        member(b"also", kind=b"1", link=b"shadow") + member(b"opened", b"open\n") + END]
	return [member(b"f", b"f\n") + END]


def config_of(case, layers):
	runtime = {"Cmd": ["/f"]}
	if case == "many-names":
		# A name of its own each, but for the first, given again last.
		runtime["Env"] = ["A=first"] + ["n%x=" % i for i in range(300000)] + ["A=last"]
	return json.dumps({"architecture": ARCH, "os": "linux", "config": runtime,
	                   "rootfs": {"type": "layers",
	                              "diff_ids": ["sha256:" + sha(l) for l in layers]}}).encode()


def archive(case, out):
	layers = layers_of(case)
	config = config_of(case, layers)
	names = ["blobs/sha256/" + sha(l) for l in layers]
	listing = json.dumps([{"Config": "blobs/sha256/" + sha(config), "RepoTags": None,
	                       "Layers": names}]).encode()
	with open(out, "wb") as f:
		f.write(member(b"manifest.json", listing))
		f.write(member(b"blobs/sha256/" + sha(config).encode(), config))
		for name, layer in zip(names, layers):
			if case == "pax-size":
				# Its size by a pax record alone, as Go writes a layer
				# past 8 GiB.
				f.write(pax(record(b"size", b"%d" % len(layer))))
				f.write(header(name.encode(), size_field=b"00000000000") + layer)
			elif case == "binary-size":
				f.write(header(name.encode(), size_field=b"\x80" + len(layer).to_bytes(11, "big")) +
				        layer)
			else:
				f.write(member(name.encode(), layer))
		f.write(END)


def tree_tar(case, out):
	body = {
		"pax-backwards": pax(BACKWARDS) + member(b"f", b"f\n"),
		"binary-size": header(b"f", size_field=b"\x80" + (3).to_bytes(11, "big")) + b"abc" +
		               b"\0" * 509 + member(b"g", b"g\n"),
		"binary-uid": member(b"f", b"f\n", uid=b"\x80" + (3000000).to_bytes(7, "big")),
		"spaces": header(b"f", size_field=b"          3 ") + b"abc" + b"\0" * 509,
		"absolute": member(b"/etc/", kind=b"5", mode=0o755) + member(b"/etc/f", b"f\n") +
		            member(b"/etc/g", kind=b"1", link=b"/etc/f"),
		"no-parents": member(b"a/b/f", b"f\n"),
		"many-dirs": lambda: b"".join(header(b"d%05d/" % i, kind=b"5", mode=0o755) for i in range(60000)),
		"beneath": member(b"l", kind=b"2", link=b"d") + member(b"d/", kind=b"5", mode=0o755) +
		           member(b"l/f", b"f\n"),
		"no-size": header(b"f", size_field=b"12x") + member(b"g", b"g\n"),
		"up": member(b"a/../../f", b"f\n"),
		"long": pax(record(b"path", b"/".join([b"n" * 200] * 25))) + member(b"f", b"f\n"),
	}[case]
	with open(out, "wb") as f:
		f.write((body() if callable(body) else body) + END)


def grow(out, go):
	# At most a minute, and 256 MB.
	with open(out, "wb", buffering=0) as f:
		f.write(b"\0" * (64 << 20))
		end = time.monotonic() + 60
		while os.path.exists(go) and time.monotonic() < end and f.tell() < 256 << 20:
			f.write(b"line\n" * 64)
			time.sleep(0.0002)


# --- a registry ---------------------------------------------------------------

def serve(case, where):
	layer = member(b"f", b"f\n") + END
	config = config_of(case, [layer])
	blobs = {sha(layer): layer, sha(config): config}
	manifest = json.dumps({
		"schemaVersion": 2, "mediaType": "application/vnd.oci.image.manifest.v1+json",
		"config": {"digest": "sha256:" + sha(config), "size": len(config)},
		"layers": [{"mediaType": "application/vnd.oci.image.layer.v1.tar",
		            "digest": "sha256:" + sha(layer), "size": len(layer)}]}).encode()
	if case == "objects":
		tree = open(os.path.join(where, "manifest"), "rb").read()
		objects = [open(os.path.join(where, name), "rb").read() for name in ("one", "two")]
		blobs = {sha(b): b for b in objects + [tree]}
		manifest = json.dumps({
			"schemaVersion": 2, "mediaType": "application/vnd.oci.image.manifest.v1+json",
			"artifactType": "application/vnd.hull.tree.v1",
			"config": {"digest": "sha256:" + sha(tree), "size": len(tree)},
			"layers": [{"mediaType": "application/vnd.hull.object.v1",
			            "digest": "sha256:" + sha(b), "size": len(b)} for b in objects]}).encode()

	class handler(http.server.BaseHTTPRequestHandler):
		def log_message(self, *given):
			pass

		def answer(self, status, body, **headers):
			self.send_response(status)
			self.send_header("Content-Length", str(len(body)))
			for name, value in headers.items():
				self.send_header(name.replace("_", "-"), value)
			self.end_headers()
			self.wfile.write(body)

		def do_GET(self):
			if case == "challenge" and "Authorization" not in self.headers:
				self.answer(401, b"{}", WWW_Authenticate='Bearer realm="http://%s/token",service="%s"' %
				            (self.headers["Host"], "s" * 1900))
				return
			if "/manifests/" in self.path:
				self.answer(200, manifest)
				return
			if case == "redirect" and "?" not in self.path:
				# As long as a store's signed URL may be, its last bytes counted.
				self.answer(307, b"", Location=self.path + "?signed=" + "s" * 6000 + "!")
				return
			if case == "redirect" and not self.path.endswith("s!"):
				self.answer(403, b"{}")
				return
			name = self.path.split("?")[0].rsplit(":", 1)[-1]
			if name not in blobs:
				self.answer(404, b"{}")
				return
			if case == "endless" and name == sha(layer):
				# More than the manifest says, until the other end has had enough.
				self.send_response(200)
				self.end_headers()
				sent = 0
				try:
					while sent < 256 << 20:
						self.wfile.write(b"\0" * 65536)
						sent += 65536
				except OSError:
					pass
				with open(os.path.join(where, "sent"), "w") as f:
					f.write("%d\n" % sent)
				return
			if case == "objects" and blobs[name] == objects[1]:
				# The second object waits for the test to have begun a gc.
				open(os.path.join(where, "asked"), "w").close()
				for _ in range(400):
					if os.path.exists(os.path.join(where, "go")):
						break
					time.sleep(0.05)
			self.answer(200, blobs[name])

	server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
	with open(os.path.join(where, "port.new"), "w") as f:
		f.write("%d\n" % server.server_address[1])
	os.rename(os.path.join(where, "port.new"), os.path.join(where, "port"))
	server.serve_forever()


if __name__ == "__main__":
	{"archive": archive, "tar": tree_tar, "serve": serve, "grow": grow}[sys.argv[1]](*sys.argv[2:])
