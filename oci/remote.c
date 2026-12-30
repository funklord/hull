/*
 * remote.c -- a registry as `hull pull` and `hull push` speak to it
 * (section 3.5): an image's name read as docker reads one, and requests
 * that answer a 401's Bearer challenge with an anonymous token once,
 * follow a redirect five deep, and send the token only to the registry's
 * own host, not to wherever its blobs are served from. See remote.h.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "json.h"
#include "remote.h"

#define MAX_REDIRECTS 5

static int say(char *why, size_t cap, const char *what, const char *detail)
{
	if (detail != NULL)
		snprintf(why, cap, "%s: %s", what, detail);
	else
		snprintf(why, cap, "%s", what);
	return -1;
}

/* --- the image's name --------------------------------------------------- */

int hull_remote_is_digest(const char *text)
{
	return strncmp(text, "sha256:", 7u) == 0 && strlen(text) == 71u &&
	       strspn(text + 7, "0123456789abcdef") == 64u;
}

int hull_remote_parse(const char *text, hull_remote_image *out, char *why, size_t cap)
{
	char        name[1024];
	char       *at;
	char       *slash;
	char       *colon;
	const char *repository;

	memset(out, 0, sizeof *out);
	if (snprintf(name, sizeof name, "%s", text) >= (int)sizeof name)
		return say(why, cap, text, "too long to be an image's name");
	if ((at = strchr(name, '@')) != NULL) {
		*at = '\0';
		if (!hull_remote_is_digest(at + 1))
			return say(why, cap, text, "its digest is not sha256: and 64 lowercase hex digits");
		snprintf(out->reference, sizeof out->reference, "%s", at + 1);
		out->by_digest = 1;
	}
	slash = strrchr(name, '/');
	colon = strrchr(name, ':');
	if (colon != NULL && (slash == NULL || colon > slash)) {
		*colon = '\0';
		if (!out->by_digest)
			snprintf(out->reference, sizeof out->reference, "%s", colon + 1);
		if (colon[1] == '\0' || strlen(colon + 1) > 128u ||
		    strspn(colon + 1, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") !=
		        strlen(colon + 1))
			return say(why, cap, text, "its tag is not one");
	}
	if (out->reference[0] == '\0')
		snprintf(out->reference, sizeof out->reference, "latest");
	/* A first part with a dot or a colon, or localhost, is a registry. */
	slash = strchr(name, '/');
	if (slash != NULL && (memchr(name, '.', (size_t)(slash - name)) != NULL ||
	                      memchr(name, ':', (size_t)(slash - name)) != NULL ||
	                      strncmp(name, "localhost/", 10u) == 0)) {
		*slash = '\0';
		if (snprintf(out->host, sizeof out->host, "%s", name) >= (int)sizeof out->host)
			return say(why, cap, text, "its registry's name is too long");
		repository = slash + 1;
	} else {
		snprintf(out->host, sizeof out->host, "docker.io");
		repository = name;
	}
	if (strcmp(out->host, "docker.io") == 0 || strcmp(out->host, "index.docker.io") == 0) {
		snprintf(out->host, sizeof out->host, "registry-1.docker.io");
		if (snprintf(out->repository, sizeof out->repository, "%s%s",
		             strchr(repository, '/') == NULL ? "library/" : "", repository) >=
		    (int)sizeof out->repository)
			return say(why, cap, text, "its repository's name is too long");
	} else if (snprintf(out->repository, sizeof out->repository, "%s", repository) >=
	           (int)sizeof out->repository) {
		return say(why, cap, text, "its repository's name is too long");
	}
	if (out->repository[0] == '\0' ||
	    strspn(out->repository, "abcdefghijklmnopqrstuvwxyz0123456789._-/") !=
	        strlen(out->repository) ||
	    strstr(out->repository, "//") != NULL || out->repository[0] == '/' ||
	    out->repository[strlen(out->repository) - 1u] == '/')
		return say(why, cap, text, "its repository is not one");
	return 0;
}

/* --- fetching ----------------------------------------------------------- */

int hull_remote_take(void *context, const uint8_t *data, size_t n, char *why, size_t cap)
{
	hull_remote_sink *s = context;

	hull_sha256_update(&s->hash, data, n);
	if (s->fd >= 0 && s->answer != NULL && s->answer->status / 100 != 2) {
		s->dropped += (long long)n;
		return s->dropped <= HULL_REMOTE_DOCUMENT ? 0 :
		       say(why, cap, "a registry's refusal is larger than 4 MiB", NULL);
	}
	if (s->fd >= 0) {
		if ((long long)n > s->limit - s->written)
			return say(why, cap, "a blob", "its length is not the size the manifest gives");
		while (n > 0u) {
			ssize_t wrote = write(s->fd, data, n);

			if (wrote < 0 && errno == EINTR)
				continue;
			if (wrote <= 0)
				return say(why, cap, "a layer could not be written", strerror(errno));
			data += wrote;
			n -= (size_t)wrote;
			s->written += wrote;
		}
		return 0;
	}
	if (s->length + n > s->cap)
		return say(why, cap, "a registry's document is larger than 4 MiB", NULL);
	memcpy(s->data + s->length, data, n);
	s->length += n;
	return 0;
}

/* Bearer realm="...",service="...",scope="..." into its parts, each a
 * buffer of its own size: one that does not fit its own is refused. */
static int challenge(const char *text, char *realm, size_t realm_cap, char *service,
                     size_t service_cap, char *scope, size_t scope_cap)
{
	const char *at = text;

	realm[0] = service[0] = scope[0] = '\0';
	if (strncasecmp(text, "Bearer ", 7u) != 0)
		return -1;
	at += 7;
	while (*at != '\0') {
		const char *equals = strchr(at, '=');
		const char *end;
		char       *into = NULL;
		size_t      cap = 0u;
		size_t      n;

		while (*at == ' ' || *at == ',')
			at++;
		if ((equals = strchr(at, '=')) == NULL || equals[1] != '"')
			break;
		if ((end = strchr(equals + 2, '"')) == NULL)
			return -1;
		if (equals - at == 5 && strncasecmp(at, "realm", 5u) == 0)
			into = realm, cap = realm_cap;
		else if (equals - at == 7 && strncasecmp(at, "service", 7u) == 0)
			into = service, cap = service_cap;
		else if (equals - at == 5 && strncasecmp(at, "scope", 5u) == 0)
			into = scope, cap = scope_cap;
		n = (size_t)(end - equals - 2);
		if (into != NULL) {
			if (n >= cap)
				return -1;
			memcpy(into, equals + 2, n);
			into[n] = '\0';
		}
		at = end + 1;
	}
	return realm[0] != '\0' ? 0 : -1;
}

static void url_encode(const char *text, char *out, size_t cap)
{
	size_t n = 0u;

	for (const unsigned char *p = (const unsigned char *)text; *p != '\0' && n + 4u < cap; p++) {
		if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
		    strchr("-_.~", *p) != NULL)
			out[n++] = (char)*p;
		else
			n += (size_t)snprintf(out + n, cap - n, "%%%02X", *p);
	}
	out[n] = '\0';
}


/* An anonymous token from the challenge's realm, for the pull's scope. */
/* --- credentials ---------------------------------------------------------- */

/* Whether an auth file's key names `host`: a host, a host and port, or a
 * URL of one, and for Docker Hub, any of the names it is filed under. */
static int names_host(const char *key, const char *host)
{
	static const char *const hub[] = { "docker.io", "index.docker.io", "registry-1.docker.io",
	                                   "registry.hub.docker.com" };
	char                     name[512];
	size_t                   n;
	int                      key_hub = 0;
	int                      host_hub = 0;

	if (strncmp(key, "https://", 8u) == 0)
		key += 8;
	else if (strncmp(key, "http://", 7u) == 0)
		key += 7;
	n = strcspn(key, "/");
	if (n >= sizeof name)
		return 0;
	memcpy(name, key, n);
	name[n] = '\0';
	for (unsigned i = 0u; i < sizeof hub / sizeof hub[0]; i++) {
		key_hub |= strcmp(name, hub[i]) == 0;
		host_hub |= strcmp(host, hub[i]) == 0;
	}
	return key_hub && host_hub ? 1 : strcmp(name, host) == 0;
}

/* The credentials one auth file holds for the session's host: 1 found, 0
 * not, a helper named instead noted in `helper`. */
static int credentials_in(hull_remote *s, const char *path)
{
	FILE           *file = fopen(path, "rb");
	char           *text;
	size_t          n;
	hull_json       doc;
	hull_json_value root;
	hull_json_value auths;
	hull_json_value key;
	hull_json_value value;
	const char     *bad;
	int             found = 0;

	if (file == NULL)
		return 0;
	text = malloc(1u << 20);
	n = text != NULL ? fread(text, 1u, 1u << 20, file) : 0u;
	fclose(file);
	if (text == NULL || n == 0u || n == 1u << 20 || hull_json_open(&doc, text, n, &root, &bad) != 0) {
		if (text != NULL)
			fprintf(stderr, "hull: %s: not an auth file hull reads, passed over\n", path);
		free(text);
		return 0;
	}
	if (hull_json_member(&doc, &root, "auths", &auths))
		for (int more = hull_json_next_member(&doc, &auths, 1, &key, &value); more && !found;
		     more = hull_json_next_member(&doc, &auths, 0, &key, &value)) {
			char name[512];
			long length;

			if (hull_json_string(&doc, &key, name, sizeof name) < 0 || !names_host(name, s->img.host))
				continue;
			length = hull_json_member_string(&doc, &value, "auth", s->basic, sizeof s->basic);
			if (length > 0 && (size_t)length == strspn(s->basic, "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
			                                                     "abcdefghijklmnopqrstuvwxyz"
			                                                     "0123456789+/="))
				found = 1;
			else
				s->basic[0] = '\0';
		}
	/* A helper is a program hull would have to run, and does not yet. */
	if (!found && s->helper[0] == '\0') {
		hull_json_value helpers;

		if (hull_json_member(&doc, &root, "credHelpers", &helpers))
			for (int more = hull_json_next_member(&doc, &helpers, 1, &key, &value); more;
			     more = hull_json_next_member(&doc, &helpers, 0, &key, &value)) {
				char name[512];

				if (hull_json_string(&doc, &key, name, sizeof name) >= 0 &&
				    names_host(name, s->img.host))
					hull_json_string(&doc, &value, s->helper, sizeof s->helper);
			}
		if (s->helper[0] == '\0')
			hull_json_member_string(&doc, &root, "credsStore", s->helper, sizeof s->helper);
	}
	memset(text, 0, n);
	free(text);
	return found;
}

/* The user's credentials for the registry, from podman's auth files and
 * then docker's, the first that has them. */
static void read_credentials(hull_remote *s)
{
	const char *home = getenv("HOME");
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	const char *config = getenv("XDG_CONFIG_HOME");
	const char *docker = getenv("DOCKER_CONFIG");
	const char *given = getenv("REGISTRY_AUTH_FILE");
	char        path[4096];

	if (s->credentials_read)
		return;
	s->credentials_read = 1;
	if (given != NULL && given[0] != '\0' && credentials_in(s, given))
		return;
	if (runtime != NULL && runtime[0] != '\0') {
		snprintf(path, sizeof path, "%s/containers/auth.json", runtime);
		if (credentials_in(s, path))
			return;
	}
	if (config != NULL && config[0] != '\0')
		snprintf(path, sizeof path, "%s/containers/auth.json", config);
	else if (home != NULL)
		snprintf(path, sizeof path, "%s/.config/containers/auth.json", home);
	else
		path[0] = '\0';
	if (path[0] != '\0' && credentials_in(s, path))
		return;
	if (docker != NULL && docker[0] != '\0')
		snprintf(path, sizeof path, "%s/config.json", docker);
	else if (home != NULL)
		snprintf(path, sizeof path, "%s/.docker/config.json", home);
	else
		return;
	credentials_in(s, path);
}

/* Why no credentials could be given. */
static int no_credentials(hull_remote *s, char *why, size_t cap)
{
	char text[256];

	if (s->helper[0] != '\0')
		snprintf(text, sizeof text, "it asks for credentials, which are with the helper "
		         "docker-credential-%s, which hull does not run", s->helper);
	else
		snprintf(text, sizeof text, "it asks for credentials, and the auth files hull reads "
		         "hold none for it");
	return say(why, cap, s->img.host, text);
}

static int authenticate(hull_remote *s, const char *text, char *why, size_t cap)
{
	char            realm[2048];
	char            service[512];
	char            scope[1024];
	char            encoded_service[1600];
	char            encoded_scope[3200];
	char            url[8192];
	uint8_t        *data = malloc(HULL_REMOTE_DOCUMENT);
	hull_remote_sink body = { .data = data, .cap = HULL_REMOTE_DOCUMENT, .fd = -1 };
	hull_json       doc;
	hull_json_value root;
	const char     *bad;
	int             result = -1;

	if (data == NULL)
		return say(why, cap, "out of memory", NULL);
	read_credentials(s);
	if (strncasecmp(text, "Basic", 5u) == 0) {
		/* The registry's own Basic: the credentials go to it alone. */
		free(data);
		if (s->basic[0] == '\0')
			return no_credentials(s, why, cap);
		s->basic_mode = 1;
		return 0;
	}
	if (challenge(text, realm, sizeof realm, service, sizeof service, scope, sizeof scope) != 0) {
		free(data);
		return say(why, cap, s->img.host, "it asks for authentication hull cannot give");
	}
	if (scope[0] == '\0')
		snprintf(scope, sizeof scope, "repository:%s:pull", s->img.repository);
	url_encode(service, encoded_service, sizeof encoded_service);
	url_encode(scope, encoded_scope, sizeof encoded_scope);
	snprintf(url, sizeof url, "%s%sservice=%s&scope=%s", realm, strchr(realm, '?') != NULL ? "&" : "?",
	         encoded_service, encoded_scope);
	hull_sha256_init(&body.hash);
	s->token[0] = '\0';
	s->authenticating = 1;
	/* The token asked for with the credentials where there are any, as
	 * docker asks: the realm is the registry's to name. */
	if (s->basic[0] != '\0') {
		char authorization[1100];

		snprintf(authorization, sizeof authorization, "Authorization: Basic %s", s->basic);
		result = hull_remote_fetch(s, url, authorization, &body, why, cap);
		memset(authorization, 0, sizeof authorization);
	} else {
		result = hull_remote_fetch(s, url, NULL, &body, why, cap);
	}
	if (result != 0 && strstr(why, "answered 401") != NULL) {
		s->authenticating = 0;
		free(data);
		return s->basic[0] != '\0' ? say(why, cap, s->img.host, "it refused the credentials "
		                                  "the auth files hold for it") :
		       no_credentials(s, why, cap);
	}
	if (result == 0) {
		result = -1;
		if (hull_json_open(&doc, (const char *)data, body.length, &root, &bad) != 0 ||
		    (hull_json_member_string(&doc, &root, "token", s->token, sizeof s->token) <= 0 &&
		     hull_json_member_string(&doc, &root, "access_token", s->token, sizeof s->token) <= 0))
			say(why, cap, realm, "its answer holds no token");
		else
			result = 0;
	} else {
		result = -1;
	}
	s->authenticating = 0;
	free(data);
	return result;
}

int hull_remote_request(hull_remote *s, const char *method, const char *url,
                        const char *const *extra, const hull_https_upload *upload,
                        hull_remote_sink *into, hull_https_response *out, char *why, size_t cap)
{
	char here[8600];   /* a Location as long as a header line may be, and a host */
	char first[300];
	int  tried_token = 0;

	snprintf(here, sizeof here, "%s", url);
	if (hull_https_host(url, first, sizeof first) != 0)
		first[0] = '\0';
	for (int hops = 0; hops <= MAX_REDIRECTS; hops++) {
		char        host[300];
		char        authorization[8300];
		const char *headers[8];
		unsigned    n = 0u;

		if (hull_https_host(here, host, sizeof host) != 0)
			return say(why, cap, here, "not an https:// URL; hull reaches registries by TLS, "
			           "or by plain HTTP on this machine's loopback");
		/* A registry elsewhere does not get to send a request to a port on
		 * this machine: an http:// URL is a loopback registry's to name. */
		if (strncmp(here, "http://", 7u) == 0 && !hull_https_host_plain(s->img.host))
			return say(why, cap, here, "plain HTTP, named by a registry that is not one");
		/* A caller's credentials go to the host it asked, not to one a
		 * redirect names. */
		for (const char *const *h = extra; h != NULL && *h != NULL && n < 6u; h++)
			if (strcmp(host, first) == 0 || strncasecmp(*h, "Authorization:", 14u) != 0)
				headers[n++] = *h;
		if (s->basic_mode && strcmp(host, s->img.host) == 0) {
			snprintf(authorization, sizeof authorization, "Authorization: Basic %s", s->basic);
			headers[n++] = authorization;
		} else if (s->token[0] != '\0' && strcmp(host, s->img.host) == 0) {
			snprintf(authorization, sizeof authorization, "Authorization: Bearer %s", s->token);
			headers[n++] = authorization;
		}
		headers[n] = NULL;
		into->length = 0u;
		hull_sha256_init(&into->hash);
		if (into->fd >= 0 && (ftruncate(into->fd, 0) != 0 || lseek(into->fd, 0, SEEK_SET) != 0))
			return say(why, cap, "a layer could not be written", strerror(errno));
		into->written = 0;
		into->dropped = 0;
		into->answer = out;
		if (hull_https_request(method, here, headers, upload, out, hull_remote_take, into, why,
		                       cap) != 0)
			return -1;
		if (out->status == 401 && !tried_token && !s->authenticating &&
		    out->authenticate[0] != '\0') {
			tried_token = 1;
			if (authenticate(s, out->authenticate, why, cap) != 0)
				return -1;
			hops--;
			continue;
		}
		if (out->status >= 300 && out->status < 400 && out->location[0] != '\0') {
			char next[8600];

			if (out->location[0] == '/')
				snprintf(next, sizeof next, "%s://%s%s",
				         strncmp(here, "http://", 7u) == 0 ? "http" : "https", host, out->location);
			else
				snprintf(next, sizeof next, "%s", out->location);
			snprintf(here, sizeof here, "%s", next);
			/* 307 and 308 keep the method and its body; the others are a
			 * GET of where they point, as HTTP has them. */
			if (out->status != 307 && out->status != 308) {
				method = "GET";
				upload = NULL;
			}
			continue;
		}
		return 0;
	}
	return say(why, cap, url, "redirected more than five times");
}

int hull_remote_fetch(hull_remote *s, const char *url, const char *header, hull_remote_sink *into,
                      char *why, size_t cap)
{
	hull_https_response response;
	const char         *headers[2] = { header, NULL };

	if (hull_remote_request(s, "GET", url, header != NULL ? headers : NULL, NULL, into, &response,
	                        why, cap) != 0) {
		into->answer = NULL;
		return -1;
	}
	into->answer = NULL;
	if (response.status != 200) {
		char status[64];

		snprintf(status, sizeof status, "the registry answered %d", response.status);
		return say(why, cap, url, response.status == 404 ? "not found there" : status);
	}
	return 0;
}

/* A body's digest, against the one that named it. */
int hull_remote_verify(hull_remote_sink *s, const char *digest, const char *what, char *why,
                       size_t cap)
{
	uint8_t raw[32];
	char    hex[65];

	hull_sha256_final(&s->hash, raw);
	hull_sha256_hex(raw, hex);
	if (!hull_remote_is_digest(digest) || strcmp(digest + 7, hex) != 0)
		return say(why, cap, what, "its content is not the digest that names it");
	return 0;
}
