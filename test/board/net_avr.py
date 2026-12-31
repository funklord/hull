"""net_avr.py -- an Arduino Uno's W5500 talked to from the host
(test/board_test.sh), test/board/net_avr.c on it. Usage: net_avr.py ADDRESS
UDP TCP, its port 7 at both. Prints a line of each: `udp True` where three
datagrams came back, `tcp True` where 40000 bytes did and a connection after
that one too, `client hello` what it said where it was asked to connect here,
and `refused` where nothing listens is on its own UART. Every wait ends."""
import random
import socket
import sys
import threading
import time

address, udp, tcp = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
line = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
line.settimeout(5)
same = True
for data in (b"x", b"hello uno", bytes(range(256)) * 2):
	line.sendto(data, (address, udp))
	same = same and line.recv(2000) == data
print("udp", same)

data = random.Random(1).randbytes(40000)
peer = socket.create_connection((address, tcp), 5)
peer.settimeout(30)
threading.Thread(target=lambda: (peer.sendall(data), peer.shutdown(socket.SHUT_WR)), daemon=True).start()
back = b""
while piece := peer.recv(4096):
	back += piece
# The firmware has one TCP socket: until it has closed it and listens again,
# a connection is reset, as nothing listens there.
again = b""
until = time.monotonic() + 10
while not again and time.monotonic() < until:
	try:
		peer = socket.create_connection((address, tcp), 5)
		peer.settimeout(5)
		peer.sendall(b"again")
		again = peer.recv(99)
		peer.close()
	except (ConnectionResetError, ConnectionRefusedError, BrokenPipeError):
		time.sleep(0.1)
print("tcp", back == data and again == b"again")

here = socket.socket()
here.bind(("127.0.0.1", 0))
here.listen(1)
here.settimeout(10)
port = here.getsockname()[1]
line.sendto(b"tcp %d" % port, (address, udp))
peer, _ = here.accept()
peer.settimeout(5)
print("client", peer.recv(99).decode().strip())
peer.sendall(b"from the host\n")
peer.close()
here.close()
line.sendto(b"lost", (address, udp))
line.sendto(b"tcp %d" % port, (address, udp))
