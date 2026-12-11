/*
 * https.c -- one request over TLS: the connection, OpenSSL's verification
 * of the peer and its name, the request, and the response's status, headers
 * and body, framed by Content-Length, by chunks, or by a closed
 * connection, and each refused when it ends short. Plain HTTP is taken from
 * a loopback peer alone, as open_conn says. See https.h.
 */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include "https.h"

#define CONNECT_SECONDS 30
#define READ_SECONDS    60
#define MAX_HEADERS     (64u << 10)

static int say(char *why, size_t cap, const char *what, const char *detail)
{
	if (detail != NULL)
		snprintf(why, cap, "%s: %s", what, detail);
	else
		snprintf(why, cap, "%s", what);
	return -1;
}

/* --- the URL ----------------------------------------------------------- */

typedef struct url {
	char host[256];
	char port[8];
	char path[8192];
	int  port_given;
	int  plain;  /* http://, which reaches a loopback peer alone */
} url;

/* Whether plain HTTP is in play at all: a registry session's, and not a
 * package fetch's, which is https:// and nothing else. */
static int plain_allowed;

void hull_https_allow_loopback(void)
{
	plain_allowed = 1;
}

/* And a digested download's, on its thread alone (https.h). */
static __thread int plain_digested;

void hull_https_plain_digested(int on)
{
	plain_digested = on;
}

static int parse_url(const char *text, url *out)
{
	const char *at;
	const char *slash;
	const char *colon;
	size_t      n;

	out->plain = (plain_allowed || plain_digested) && strncmp(text, "http://", 7u) == 0;
	if (!out->plain && strncmp(text, "https://", 8u) != 0)
		return -1;
	at = text + (out->plain ? 7 : 8);
	slash = strchr(at, '/');
	n = slash != NULL ? (size_t)(slash - at) : strlen(at);
	if (n == 0u || n >= sizeof out->host || memchr(at, '[', n) != NULL || memchr(at, '@', n) != NULL)
		return -1;
	colon = memchr(at, ':', n);
	out->port_given = colon != NULL;
	if (colon != NULL) {
		size_t digits = n - (size_t)(colon - at) - 1u;

		if (digits == 0u || digits >= sizeof out->port ||
		    strspn(colon + 1, "0123456789") < digits)
			return -1;
		memcpy(out->port, colon + 1, digits);
		out->port[digits] = '\0';
		n = (size_t)(colon - at);
	} else {
		strcpy(out->port, out->plain ? "80" : "443");
	}
	memcpy(out->host, at, n);
	out->host[n] = '\0';
	if (snprintf(out->path, sizeof out->path, "%s", slash != NULL ? slash : "/") >=
	    (int)sizeof out->path)
		return -1;
	/* Nothing a request line or a header could be broken by. */
	for (const char *p = out->path; *p != '\0'; p++)
		if ((unsigned char)*p <= 0x20u || *p == 0x7f)
			return -1;
	return 0;
}

int hull_https_host(const char *text, char *out, size_t cap)
{
	url u;

	if (parse_url(text, &u) != 0)
		return -1;
	return snprintf(out, cap, "%s%s%s", u.host, u.port_given ? ":" : "",
	                u.port_given ? u.port : "") < (int)cap ? 0 : -1;
}

/* --- the connection ---------------------------------------------------- */

typedef struct conn {
	int     fd;
	SSL    *ssl;
	uint8_t buffer[16384];
	size_t  at;
	size_t  length;
	int     clean;  /* the peer ended with a TLS close, not a cut */
	int     plain;  /* no TLS: a loopback peer's plain HTTP */
} conn;

static int dial(const url *u, char *why, size_t cap)
{
	struct addrinfo  hints = { 0 };
	struct addrinfo *found;
	struct addrinfo *a;
	int              fd = -1;
	int              status;

	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if ((status = getaddrinfo(u->host, u->port, &hints, &found)) != 0)
		return say(why, cap, u->host, gai_strerror(status));
	snprintf(why, cap, "%s: no address to reach", u->host);
	for (a = found; a != NULL && fd < 0; a = a->ai_next) {
		struct pollfd  p;
		struct timeval limit = { READ_SECONDS, 0 };
		int            error = 0;
		socklen_t      size = sizeof error;

		fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
		if (fd < 0)
			continue;
		if (connect(fd, a->ai_addr, a->ai_addrlen) != 0 && errno != EINPROGRESS) {
			say(why, cap, u->host, strerror(errno));
			close(fd);
			fd = -1;
			continue;
		}
		p = (struct pollfd){ fd, POLLOUT, 0 };
		if (poll(&p, 1u, CONNECT_SECONDS * 1000) != 1 ||
		    getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
			say(why, cap, u->host, error != 0 ? strerror(error) : "the connection timed out");
			close(fd);
			fd = -1;
			continue;
		}
		fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
	}
	freeaddrinfo(found);
	return fd;
}

static SSL_CTX *context(void)
{
	static SSL_CTX *made;

	if (made == NULL && (made = SSL_CTX_new(TLS_client_method())) != NULL) {
		SSL_CTX_set_min_proto_version(made, TLS1_2_VERSION);
		SSL_CTX_set_verify(made, SSL_VERIFY_PEER, NULL);
		if (SSL_CTX_set_default_verify_paths(made) != 1) {
			SSL_CTX_free(made);
			made = NULL;
		}
	}
	return made;
}

static void tls_reason(const url *u, SSL *ssl, char *why, size_t cap)
{
	long          verified = SSL_get_verify_result(ssl);
	unsigned long error = ERR_get_error();
	char          text[256];

	if (verified != X509_V_OK) {
		say(why, cap, u->host, X509_verify_cert_error_string(verified));
	} else {
		ERR_error_string_n(error, text, sizeof text);
		say(why, cap, u->host, error != 0u ? text : "the TLS handshake failed");
	}
	ERR_clear_error();
}

/* Whether `fd` is connected to this machine's own loopback: asked of the
 * socket, so that no name, and nothing a resolver answers, can make it so. */
static int peer_is_loopback(int fd)
{
	struct sockaddr_storage peer;
	socklen_t               size = sizeof peer;

	if (getpeername(fd, (struct sockaddr *)&peer, &size) != 0)
		return 0;
	if (peer.ss_family == AF_INET)
		return (ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr) >> 24) == 127u;
	if (peer.ss_family == AF_INET6) {
		const struct in6_addr *a = &((struct sockaddr_in6 *)&peer)->sin6_addr;

		return IN6_IS_ADDR_LOOPBACK(a) || (IN6_IS_ADDR_V4MAPPED(a) && a->s6_addr[12] == 127u);
	}
	return 0;
}

/* Whether the peer said anything of TLS, a handshake message or an alert. */
static void heard_tls(int write_p, int version, int content_type, const void *data, size_t n,
                      SSL *ssl, void *arg)
{
	(void)version;
	(void)data;
	(void)n;
	(void)ssl;
	if (!write_p && (content_type == SSL3_RT_HANDSHAKE || content_type == SSL3_RT_ALERT))
		*(int *)arg = 1;
}

/* The loopback peers this process has met speaking plain HTTP, by host and
 * port, so that each later request of a pull goes straight to it. */
static char plain_peers[8][sizeof ((url *)0)->host + 8u];

static int known_plain(const url *u)
{
	char name[sizeof plain_peers[0]];

	snprintf(name, sizeof name, "%s:%s", u->host, u->port);
	for (unsigned i = 0u; i < sizeof plain_peers / sizeof plain_peers[0]; i++)
		if (strcmp(plain_peers[i], name) == 0)
			return 1;
	return 0;
}

int hull_https_host_plain(const char *host)
{
	char text[320];
	url  u;

	snprintf(text, sizeof text, "https://%s", host);
	return parse_url(text, &u) == 0 && known_plain(&u);
}

static void remember_plain(const url *u)
{
	static unsigned next;

	snprintf(plain_peers[next % 8u], sizeof plain_peers[0], "%s:%s", u->host, u->port);
	next++;
}

/* --- a proxy ------------------------------------------------------------ */

/*
 * HTTPS_PROXY, as Go's net/http reads it, which is docker's reading too:
 * https_proxy or HTTPS_PROXY, an http:// proxy, or host:port taken as one,
 * user:password in it sent as Basic; NO_PROXY's names are reached directly,
 * and so is loopback, always, which no proxy can reach for us. TLS goes
 * through the proxy's CONNECT tunnel to the registry, held to the
 * registry's certificate as without one: the proxy sees a name and bytes.
 */
typedef struct proxy {
	url  at;
	char basic[700];  /* base64 of user:password, or empty */
	char text[96];    /* how it is named in a refusal */
} proxy;

static const char *either_env(const char *lower, const char *upper)
{
	const char *value = getenv(lower);

	if (value == NULL || value[0] == '\0')
		value = getenv(upper);
	return value != NULL && value[0] != '\0' ? value : NULL;
}

static int is_loopback_name(const char *host)
{
	struct in_addr  four;
	struct in6_addr six;
	size_t          n = strlen(host);

	if (strcasecmp(host, "localhost") == 0 ||
	    (n > 10u && strcasecmp(host + n - 10u, ".localhost") == 0))
		return 1;
	if (inet_pton(AF_INET, host, &four) == 1)
		return (ntohl(four.s_addr) >> 24) == 127u;
	return inet_pton(AF_INET6, host, &six) == 1 && IN6_IS_ADDR_LOOPBACK(&six);
}

/* Whether one NO_PROXY entry, `entry` of `n` bytes, names the host. */
static int no_proxy_entry(const char *entry, size_t n, const url *u)
{
	char           name[300];
	char          *colon;
	char          *slash;
	struct in_addr net;
	struct in_addr host;
	size_t         hn = strlen(u->host);
	int            subdomains_only = 0;

	while (n > 0u && (*entry == ' ' || *entry == '\t'))
		entry++, n--;
	while (n > 0u && (entry[n - 1u] == ' ' || entry[n - 1u] == '\t'))
		n--;
	if (n == 0u || n >= sizeof name)
		return 0;
	memcpy(name, entry, n);
	name[n] = '\0';
	if (strcmp(name, "*") == 0)
		return 1;
	/* An IPv4 network, 10.0.0.0/8. */
	if ((slash = strchr(name, '/')) != NULL) {
		long bits = strtol(slash + 1, NULL, 10);

		*slash = '\0';
		if (bits < 0 || bits > 32 || inet_pton(AF_INET, name, &net) != 1 ||
		    inet_pton(AF_INET, u->host, &host) != 1)
			return 0;
		return bits == 0 || ((ntohl(net.s_addr) ^ ntohl(host.s_addr)) >> (32 - bits)) == 0u;
	}
	/* A port, where given, must be the URL's. */
	if ((colon = strrchr(name, ':')) != NULL && strchr(name, ':') == colon) {
		*colon = '\0';
		if (strcmp(colon + 1, u->port) != 0)
			return 0;
	}
	if (name[0] == '*' && name[1] == '.')
		memmove(name, name + 1, strlen(name));
	if (name[0] == '.') {
		subdomains_only = 1;
		memmove(name, name + 1, strlen(name));
	}
	n = strlen(name);
	if (n == 0u)
		return 0;
	if (!subdomains_only && strcasecmp(u->host, name) == 0)
		return 1;
	return hn > n && u->host[hn - n - 1u] == '.' && strcasecmp(u->host + hn - n, name) == 0;
}

static int no_proxy_names(const url *u)
{
	const char *list = either_env("no_proxy", "NO_PROXY");

	while (list != NULL && *list != '\0') {
		const char *comma = strchr(list, ',');
		size_t      n = comma != NULL ? (size_t)(comma - list) : strlen(list);

		if (no_proxy_entry(list, n, u))
			return 1;
		list = comma != NULL ? comma + 1 : NULL;
	}
	return 0;
}

static void unpercent(char *text)
{
	char *to = text;

	for (const char *p = text; *p != '\0'; p++) {
		unsigned value;

		if (p[0] == '%' && sscanf(p + 1, "%2x", &value) == 1 && p[1] != '\0' && p[2] != '\0') {
			*to++ = (char)value;
			p += 2;
		} else {
			*to++ = *p;
		}
	}
	*to = '\0';
}

/* The proxy for `u`, into `out`: 1, 0 where it is reached directly, or -1
 * with `why` where HTTPS_PROXY names nothing this can use. */
static int proxy_for(const url *u, proxy *out, char *why, size_t cap)
{
	const char *given = either_env("https_proxy", "HTTPS_PROXY");
	char        text[1024];
	char        credentials[512] = "";
	char       *at;
	char       *rest;
	char       *end;

	memset(out, 0, sizeof *out);
	if (given == NULL || is_loopback_name(u->host) || no_proxy_names(u))
		return 0;
	if (strstr(given, "://") != NULL && strncmp(given, "http://", 7u) != 0)
		return say(why, cap, "HTTPS_PROXY",
		           "names a proxy of a kind hull does not speak; an http:// one is");
	if (snprintf(text, sizeof text, "%s", strncmp(given, "http://", 7u) == 0 ? given + 7 : given) >=
	    (int)sizeof text)
		return say(why, cap, "HTTPS_PROXY", "is too long");
	if ((end = strchr(text, '/')) != NULL)
		*end = '\0';
	rest = text;
	if ((at = strrchr(text, '@')) != NULL) {
		*at = '\0';
		if (strlen(text) >= sizeof credentials)
			return say(why, cap, "HTTPS_PROXY", "has credentials too long");
		memcpy(credentials, text, strlen(text) + 1u);
		unpercent(credentials);
		rest = at + 1;
	}
	snprintf(out->text, sizeof out->text, "the proxy %.80s", rest);
	{
		/* Its host and port read as a URL's; dialled, never spoken TLS to,
		 * and port 80 unless given, as Go's. */
		char spelled[sizeof text + 16u];

		snprintf(spelled, sizeof spelled, "https://%s/", rest);
		if (parse_url(spelled, &out->at) != 0)
			return say(why, cap, "HTTPS_PROXY", "is not host:port");
		if (!out->at.port_given)
			strcpy(out->at.port, "80");
	}
	if (credentials[0] != '\0')
		EVP_EncodeBlock((unsigned char *)out->basic, (const unsigned char *)credentials,
		                (int)strlen(credentials));
	return 1;
}

/* A connection to `u` through `p`'s CONNECT: the socket, or -1 with `why`. */
static int tunnel(const proxy *p, const url *u, char *why, size_t cap)
{
	char   request[1200];
	char   answer[8192];
	size_t have = 0u;
	int    fd;
	int    length;
	int    status = 0;

	if ((fd = dial(&p->at, why, cap)) < 0)
		return -1;
	length = snprintf(request, sizeof request,
	                  "CONNECT %s:%s HTTP/1.1\r\nHost: %s:%s\r\n%s%s%s\r\n", u->host, u->port,
	                  u->host, u->port, p->basic[0] != '\0' ? "Proxy-Authorization: Basic " : "",
	                  p->basic, p->basic[0] != '\0' ? "\r\n" : "");
	if (length <= 0 || length >= (int)sizeof request ||
	    send(fd, request, (size_t)length, MSG_NOSIGNAL) != length) {
		close(fd);
		return say(why, cap, p->text, "could not be asked for a tunnel");
	}
	/* A byte at a time, so that nothing of the tunnel's is read here. */
	while (have + 1u < sizeof answer) {
		ssize_t got = recv(fd, answer + have, 1u, 0);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		have++;
		answer[have] = '\0';
		if (have >= 4u && memcmp(answer + have - 4u, "\r\n\r\n", 4u) == 0)
			break;
	}
	answer[have] = '\0';
	if (have < 4u || memcmp(answer + have - 4u, "\r\n\r\n", 4u) != 0 ||
	    sscanf(answer, "HTTP/1.%*1[01] %d", &status) != 1) {
		close(fd);
		return say(why, cap, p->text, "did not answer its CONNECT");
	}
	if (status != 200) {
		char detail[400];

		close(fd);
		snprintf(detail, sizeof detail, "answered %d to CONNECT %s:%s%s", status, u->host, u->port,
		         status == 407 ? ", wanting credentials: http://USER:PASSWORD@HOST:PORT" : "");
		return say(why, cap, p->text, detail);
	}
	return fd;
}

/*
 * The connection. TLS always, but for one case, docker's: a registry on this
 * machine's loopback, every hull machine's address being there, may speak
 * plain HTTP, since nothing between it and us can read or change the bytes.
 * The test is the connected socket's peer. A peer that speaks TLS keeps
 * being held to its certificate: a handshake that failed having heard any
 * TLS from the peer is a refusal, never a reason to try without. Only a peer
 * that said nothing of TLS at all is met again in plain.
 */
static int open_conn(conn *c, const url *u, char *why, size_t cap)
{
	SSL_CTX        *ctx = context();
	struct in6_addr address;
	proxy           through;
	int             proxied = 0;
	int             spoke_tls = 0;
	int             connected;
	int             literal = inet_pton(AF_INET, u->host, &address) == 1 ||
	                          inet_pton(AF_INET6, u->host, &address) == 1;

	memset(c, 0, sizeof *c);
	c->fd = -1;
	if (ctx == NULL)
		return say(why, cap, "TLS", "the host's trust store could not be read");
	if (!u->plain && !(plain_allowed && known_plain(u)) &&
	    (proxied = proxy_for(u, &through, why, cap)) < 0)
		return -1;
	if ((c->fd = proxied ? tunnel(&through, u, why, cap) : dial(u, why, cap)) < 0)
		return -1;
	if (u->plain || (plain_allowed && known_plain(u))) {
		c->plain = 1;
		return plain_digested || peer_is_loopback(c->fd) ? 0 :
		       say(why, cap, u->host, "plain HTTP is taken from this machine's loopback alone");
	}
	if ((c->ssl = SSL_new(ctx)) == NULL || SSL_set_fd(c->ssl, c->fd) != 1)
		return say(why, cap, u->host, "TLS could not be begun");
	/* The peer's certificate must name the host the URL does: by DNS
	 * name, which SNI also sends, or by address. */
	if (literal ? X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(c->ssl), u->host) != 1 :
	              SSL_set_tlsext_host_name(c->ssl, u->host) != 1 || SSL_set1_host(c->ssl, u->host) != 1)
		return say(why, cap, u->host, "its name could not be set to be verified");
	SSL_set_msg_callback(c->ssl, heard_tls);
	SSL_set_msg_callback_arg(c->ssl, &spoke_tls);
	connected = SSL_connect(c->ssl) == 1;
	/* spoke_tls is this function's, and TLS 1.3 sends its session tickets
	 * after the handshake: left set, each is a write to a dead stack frame. */
	SSL_set_msg_callback(c->ssl, NULL);
	SSL_set_msg_callback_arg(c->ssl, NULL);
	if (!connected || SSL_get_verify_result(c->ssl) != X509_V_OK) {
		/* Through a proxy the peer is the proxy, however near. */
		if (plain_allowed && !proxied && !spoke_tls && peer_is_loopback(c->fd)) {
			ERR_clear_error();
			SSL_free(c->ssl);
			close(c->fd);
			c->ssl = NULL;
			if ((c->fd = dial(u, why, cap)) < 0)
				return -1;
			if (!peer_is_loopback(c->fd))
				return say(why, cap, u->host, "plain HTTP is taken from this machine's loopback alone");
			c->plain = 1;
			remember_plain(u);
			return 0;
		}
		tls_reason(u, c->ssl, why, cap);
		return -1;
	}
	return 0;
}

static void close_conn(conn *c)
{
	if (c->ssl != NULL)
		SSL_free(c->ssl);
	if (c->fd >= 0)
		close(c->fd);
	c->ssl = NULL;
	c->fd = -1;
}

static int send_all(conn *c, const char *data, size_t n)
{
	while (n > 0u) {
		int sent = c->plain ? (int)send(c->fd, data, n > 65536u ? 65536u : n, MSG_NOSIGNAL) :
		           SSL_write(c->ssl, data, n > 65536u ? 65536 : (int)n);

		if (sent <= 0)
			return -1;
		data += sent;
		n -= (size_t)sent;
	}
	return 0;
}

/* More into the buffer: 1, 0 at the end, -1 on an error. */
static int fill(conn *c)
{
	int got;

	if (c->at < c->length)
		return 1;
	c->at = c->length = 0u;
	if (c->plain) {
		ssize_t n = recv(c->fd, c->buffer, sizeof c->buffer, 0);

		if (n < 0)
			return -1;
		c->length = (size_t)n;
		c->clean  = n == 0;  /* a close is all the end plain HTTP has */
		return n > 0;
	}
	got = SSL_read(c->ssl, c->buffer, (int)sizeof c->buffer);
	if (got > 0) {
		c->length = (size_t)got;
		return 1;
	}
	switch (SSL_get_error(c->ssl, got)) {
	case SSL_ERROR_ZERO_RETURN:
		c->clean = 1;
		return 0;
	case SSL_ERROR_SYSCALL:
	case SSL_ERROR_SSL:
		/* A cut with no TLS close: an end, but not a clean one. */
		ERR_clear_error();
		return errno == EAGAIN || errno == EWOULDBLOCK ? -1 : 0;
	default:
		return -1;
	}
}

/* A line, CRLF or LF ended, its end taken off: its length, or -1. */
static long read_line(conn *c, char *out, size_t cap)
{
	size_t n = 0u;

	for (;;) {
		int more = fill(c);

		if (more <= 0)
			return -1;
		while (c->at < c->length) {
			char ch = (char)c->buffer[c->at++];

			if (ch == '\n') {
				if (n > 0u && out[n - 1u] == '\r')
					n--;
				out[n] = '\0';
				return (long)n;
			}
			if (n + 1u >= cap)
				return -1;
			out[n++] = ch;
		}
	}
}

/* `n` bytes of body to `body`, or to the end where `n` is -1. */
static int read_body(conn *c, long long n, hull_https_body body, void *context, char *why,
                     size_t cap, const char *host)
{
	while (n != 0) {
		size_t take;
		int    more = fill(c);

		if (more < 0)
			return say(why, cap, host, "the response could not be read");
		if (more == 0) {
			if (n > 0)
				return say(why, cap, host, "the response ended before its length");
			if (!c->clean)
				return say(why, cap, host, "the response was cut off, with no TLS close");
			return 0;
		}
		take = c->length - c->at;
		if (n > 0 && (unsigned long long)take > (unsigned long long)n)
			take = (size_t)n;
		if (body(context, c->buffer + c->at, take, why, cap) != 0)
			return -1;
		c->at += take;
		if (n > 0)
			n -= (long long)take;
	}
	return 0;
}

static int read_chunks(conn *c, hull_https_body body, void *context, char *why, size_t cap,
                       const char *host)
{
	char line[1024];

	for (;;) {
		char              *end;
		unsigned long long size;

		if (read_line(c, line, sizeof line) < 0)
			return say(why, cap, host, "a chunk's size could not be read");
		errno = 0;
		size = strtoull(line, &end, 16);
		if (end == line || errno != 0 || (*end != '\0' && *end != ';' && *end != ' ') ||
		    size > (1ull << 40))
			return say(why, cap, host, "a chunk's size is not one");
		if (size == 0u)
			break;
		if (read_body(c, (long long)size, body, context, why, cap, host) != 0)
			return -1;
		if (read_line(c, line, sizeof line) != 0)
			return say(why, cap, host, "a chunk is not ended where its size says");
	}
	/* Trailers, read and dropped, to the empty line. */
	for (unsigned i = 0u; i < 64u; i++) {
		long n = read_line(c, line, sizeof line);

		if (n < 0)
			return say(why, cap, host, "the chunks' trailer could not be read");
		if (n == 0)
			return 0;
	}
	return say(why, cap, host, "the chunks' trailer is too long");
}

static void header_value(const char *line, const char *name, char *out, size_t cap)
{
	size_t n = strlen(name);

	if (strncasecmp(line, name, n) != 0 || line[n] != ':' || out[0] != '\0')
		return;
	line += n + 1u;
	while (*line == ' ' || *line == '\t')
		line++;
	snprintf(out, cap, "%s", line);
}

/* The upload's bytes after the request's head. */
static int send_upload(conn *c, const hull_https_upload *upload, const char *host, char *why,
                       size_t cap)
{
	uint8_t   buffer[65536];
	long long left = upload->length;

	if (upload->data != NULL)
		return send_all(c, (const char *)upload->data, (size_t)upload->length) == 0 ? 0 :
		       say(why, cap, host, "the request's body could not be sent");
	if (lseek(upload->fd, 0, SEEK_SET) != 0)
		return say(why, cap, "the body to send", strerror(errno));
	while (left > 0) {
		size_t  want = left > (long long)sizeof buffer ? sizeof buffer : (size_t)left;
		ssize_t got = read(upload->fd, buffer, want);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			return say(why, cap, "the body to send", got < 0 ? strerror(errno) : "it ended short");
		if (send_all(c, (const char *)buffer, (size_t)got) != 0)
			return say(why, cap, host, "the request's body could not be sent");
		left -= got;
	}
	return 0;
}

int hull_https_get(const char *text, const char *const *headers, hull_https_response *out,
                   hull_https_body body, void *context, char *why, size_t cap)
{
	return hull_https_request("GET", text, headers, NULL, out, body, context, why, cap);
}

int hull_https_request(const char *method, const char *text, const char *const *headers,
                       const hull_https_upload *upload, hull_https_response *out,
                       hull_https_body body, void *context, char *why, size_t cap)
{
	int    sends = strcmp(method, "POST") == 0 || strcmp(method, "PUT") == 0;
	int    agent_given = 0;
	url    u;
	conn   c;
	char  *request;
	size_t length = 0u;
	size_t room = 16384u;
	char   line[8192];
	char   encoding[256] = "";
	char   content_length[64] = "";
	size_t header_bytes = 0u;
	int    result = -1;
	int    chunked;

	memset(out, 0, sizeof *out);
	out->length = -1;
	if (parse_url(text, &u) != 0)
		return say(why, cap, text, "not a URL this reads");
	for (const char *const *h = headers; h != NULL && *h != NULL; h++) {
		room += strlen(*h) + 2u;
		if (strpbrk(*h, "\r\n") != NULL)
			return say(why, cap, *h, "a header holding a line break");
	}
	if ((request = malloc(room)) == NULL)
		return say(why, cap, "out of memory", NULL);
	if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0 && !sends) {
		free(request);
		return say(why, cap, method, "not a method this sends");
	}
	/* hull's agent, unless the caller names one: Apple's recovery service
	 * answers its own alone. */
	for (const char *const *h = headers; h != NULL && *h != NULL && !agent_given; h++)
		agent_given = strncasecmp(*h, "User-Agent:", 11u) == 0;
	length = (size_t)snprintf(request, room,
	                          "%s %s HTTP/1.1\r\nHost: %s%s%s\r\n%s"
	                          "Accept-Encoding: identity\r\nConnection: close\r\n",
	                          method, u.path, u.host, u.port_given ? ":" : "",
	                          u.port_given ? u.port : "", agent_given ? "" : "User-Agent: hull\r\n");
	for (const char *const *h = headers; h != NULL && *h != NULL; h++)
		length += (size_t)snprintf(request + length, room - length, "%s\r\n", *h);
	if (sends)
		length += (size_t)snprintf(request + length, room - length, "Content-Length: %lld\r\n",
		                           upload != NULL ? upload->length : 0);
	length += (size_t)snprintf(request + length, room - length, "\r\n");
	if (open_conn(&c, &u, why, cap) != 0)
		goto done;
	if (send_all(&c, request, length) != 0) {
		say(why, cap, u.host, "the request could not be sent");
		goto done;
	}
	if (sends && upload != NULL && upload->length > 0 &&
	    send_upload(&c, upload, u.host, why, cap) != 0)
		goto done;
	if (read_line(&c, line, sizeof line) < 0 || strncmp(line, "HTTP/1.", 7u) != 0 ||
	    strlen(line) < 12u || line[8] != ' ' || strspn(line + 9, "0123456789") < 3u) {
		say(why, cap, u.host, "it did not answer with an HTTP status");
		goto done;
	}
	out->status = atoi(line + 9);
	for (;;) {
		long n = read_line(&c, line, sizeof line);

		if (n < 0 || (header_bytes += (size_t)n) > MAX_HEADERS) {
			say(why, cap, u.host, "its headers could not be read, or are too long");
			goto done;
		}
		if (n == 0)
			break;
		header_value(line, "Content-Length", content_length, sizeof content_length);
		header_value(line, "Transfer-Encoding", encoding, sizeof encoding);
		header_value(line, "Location", out->location, sizeof out->location);
		header_value(line, "WWW-Authenticate", out->authenticate, sizeof out->authenticate);
		header_value(line, "Content-Type", out->content_type, sizeof out->content_type);
		header_value(line, "Docker-Content-Digest", out->digest, sizeof out->digest);
		header_value(line, "Set-Cookie", out->cookie, sizeof out->cookie);
		/* NAME=VALUE alone, its attributes no part of what is sent back. */
		if (out->cookie[0] != '\0' && strchr(out->cookie, ';') != NULL)
			*strchr(out->cookie, ';') = '\0';
	}
	if (content_length[0] != '\0') {
		char *end;

		errno = 0;
		out->length = strtoll(content_length, &end, 10);
		if (end == content_length || *end != '\0' || errno != 0 || out->length < 0) {
			say(why, cap, u.host, "a Content-Length that is not one");
			goto done;
		}
	}
	/* A redirect's body is nobody's, nor a HEAD's, which has none; the
	 * connection goes with it. */
	if (strcmp(method, "HEAD") == 0 || out->status == 301 || out->status == 302 || out->status == 303 || out->status == 307 ||
	    out->status == 308 || out->status == 204 || out->status == 304) {
		result = 0;
		goto done;
	}
	chunked = strcasestr(encoding, "chunked") != NULL;
	if (chunked)
		result = read_chunks(&c, body, context, why, cap, u.host);
	else
		result = read_body(&c, out->length, body, context, why, cap, u.host);
done:
	close_conn(&c);
	free(request);
	return result;
}
