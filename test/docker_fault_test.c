/*
 * docker_fault_test.c -- the docker engine (engine/docker.c, included for
 * its own functions) against a daemon that is this test's own: a thread on
 * a unix socket that answers what each case tells it to, so what a
 * container leaves behind can be as odd as a workload makes it. No docker
 * is asked. It writes in $BUILD_DIR/test/docker_fault, clears it at its
 * start and its end, and ends by an alarm where a step hangs.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <unistd.h>

/* The engine's closes counted where they close nothing: in a core of many
 * threads such a number is by then another's. */
static int closed(int fd);
#define close closed
#include "../engine/docker.c"
#undef close

static unsigned cases;
static unsigned failures;
static unsigned closed_twice;
static char     logged[2000];
static char     root[PATH_MAX];

static int closed(int fd)
{
	int result = close(fd);

	if (result != 0 && errno == EBADF)
		__atomic_add_fetch(&closed_twice, 1u, __ATOMIC_SEQ_CST);
	return result;
}

static void check(const char *what, int held, const char *said)
{
	cases++;
	if (!held) {
		failures++;
		printf("docker_fault: %s: failed: %s\n", what, said);
	}
}

static void on_data(hull_core *core, hull_stream *st, int which, const uint8_t *data, size_t n)
{
	size_t at = strlen(logged);

	(void)core;
	(void)st;
	(void)which;
	snprintf(logged + at, sizeof logged - at, "%.*s", (int)n, (const char *)data);
}

static const hull_host_ops test_host = { .struct_size = sizeof test_host, .on_data = on_data };

/* --- the daemon ---------------------------------------------------------- */

/* What it says a container changed, and the container's export. */
static text changes;
static text export;

static void answer_with(int fd, const char *status, const char *body, size_t n)
{
	char head[200];
	int  length = snprintf(head, sizeof head, "HTTP/1.0 %s\r\nContent-Length: %zu\r\n\r\n",
	                       status, n);

	if (send(fd, head, (size_t)length, MSG_NOSIGNAL) == length)
		for (size_t at = 0u; at < n;) {
			ssize_t sent = send(fd, body + at, n - at, MSG_NOSIGNAL);

			if (sent <= 0)
				break;
			at += (size_t)sent;
		}
}

static void serve(int fd)
{
	char        head[8192];
	char        rest[65536];
	size_t      n = 0u;
	const char *length;

	while (n + 1u < sizeof head && read(fd, head + n, 1u) == 1) {
		n++;
		if (n >= 4u && memcmp(head + n - 4u, "\r\n\r\n", 4u) == 0)
			break;
	}
	head[n] = '\0';
	length = strstr(head, "Content-Length: ");
	for (unsigned long long left = length != NULL ? strtoull(length + 16, NULL, 10) : 0u;
	     left > 0u;) {
		ssize_t got = read(fd, rest, left < sizeof rest ? (size_t)left : sizeof rest);

		if (got <= 0)
			break;
		left -= (unsigned long long)got;
	}
	*strchr(head, '\n') = '\0';
	if (strstr(head, "/changes ") != NULL)
		answer_with(fd, "200 OK", changes.data, changes.length);
	else if (strstr(head, "/export ") != NULL)
		answer_with(fd, "200 OK", export.data, export.length);
	else if (strstr(head, "/containers/") != NULL)
		answer_with(fd, "200 OK", "{\"Mounts\":[]}", 13u);
	else if (strstr(head, "/images/load") != NULL || strstr(head, "/images/json") != NULL)
		answer_with(fd, "200 OK", "[]", 2u);
	else
		answer_with(fd, "404 Not Found", "{}", 2u);
}

static void *daemon_thread(void *arg)
{
	int listener = *(int *)arg;

	for (;;) {
		int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC);

		if (fd < 0)
			return NULL;
		serve(fd);
		close(fd);
	}
}

/* --- a container's end --------------------------------------------------- */

/* The next container: nothing changed, its export begun. */
static void begin(void)
{
	free(changes.data);
	free(export.data);
	changes = export = (text){ 0 };
	add_text(&changes, "[");
	logged[0] = '\0';
}

/* `path`, as the daemon writes it in JSON, changed so: 0 changed, 1 added,
 * 2 deleted. */
static void changed(const char *path, int kind)
{
	addf(&changes, "%s{\"Path\":\"%s\",\"Kind\":%d}", changes.length > 1u ? "," : "", path, kind);
}

/* An entry of the export; a file holds `data`. */
static void entry(const char *name, char type, unsigned mode, const char *data)
{
	tar_entry(&export, name, mode, type, data, data != NULL ? strlen(data) : 0u);
}

/* The changes and the export ended, and the container's writes put into
 * `upper`: the code its workload's 0 becomes. */
static long keep(const char *upper)
{
	static const char end[1024];
	hull_machine      m;
	long              code = 0;

	memset(&m, 0, sizeof m);
	strcpy(m.id, "0123");
	add_text(&changes, "]");
	add(&export, end, sizeof end);
	m.upper_fd = open(upper, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	write_upper(&m, &code);
	close(m.upper_fd);
	return code;
}

/* An upper of its own for a case, by its name, in `out`. */
static const char *upper_named(const char *name)
{
	static char path[PATH_MAX + 64];

	snprintf(path, sizeof path, "%s/%s", root, name);
	if (mkdir(path, 0755) != 0) {
		printf("docker_fault: %s: %s\n", path, strerror(errno));
		exit(1);
	}
	return path;
}

static int holds(const char *upper, const char *name, const char *data)
{
	char    path[2 * PATH_MAX];
	char    found[256] = "";
	int     fd;
	ssize_t n;

	snprintf(path, sizeof path, "%s/%s", upper, name);
	if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
		return 0;
	n = read(fd, found, sizeof found - 1u);
	close(fd);
	return n == (ssize_t)strlen(data) && memcmp(found, data, (size_t)n) == 0;
}

static int whiteout(const char *upper, const char *name)
{
	char        path[2 * PATH_MAX];
	struct stat there;

	snprintf(path, sizeof path, "%s/%s", upper, name);
	return lstat(path, &there) == 0 && S_ISCHR(there.st_mode) && there.st_rdev == makedev(0, 0);
}

/* The daemon writes JSON as Go does: `&`, `<` and `>` of a name as \u0026,
 * \u003c and \u003e, and a byte that is no UTF-8 as \ufffd. */
static void names_escaped(void)
{
	const char *upper = upper_named("names");
	long        code;

	begin();
	changed("/a\\u0026b", 1);
	changed("/q\\\"\\\\", 1);
	changed("/c\\u003cd\\u003e", 2);
	add_text(&changes, ",{\"Kind\":1,\"Path\":\"/first\"}");
	changed("/caf\\ufffd", 1);
	entry("a&b", '0', 0644u, "kept");
	entry("first", '0', 0644u, "first");
	entry("q\"\\", '0', 0644u, "quoted");
	code = keep(upper);
	check("an upper of escaped names is kept", code == 0, logged);
	check("a file whose name has an ampersand is in it", holds(upper, "a&b", "kept"), logged);
	check("and one with a quote and a backslash", holds(upper, "q\"\\", "quoted"), logged);
	check("and one whose kind the daemon gives before its path", holds(upper, "first", "first"), logged);
	check("a name the daemon cannot tell is said", strstr(logged, "1 changes not kept") != NULL, logged);
	check("and a deleted one's whiteout has its name", whiteout(upper, "c<d>"), logged);
}

/* A dir source of two layers loaded into the daemon, whose answer closes
 * the connection it came by. */
static void loaded_once(void)
{
	layer_in    trees[2];
	char        one[PATH_MAX + 64];
	char        image[256];
	char        detail[512] = "";
	const char *reason;

	memset(trees, 0, sizeof trees);
	snprintf(one, sizeof one, "%s", upper_named("one"));
	trees[0].tree = one;
	trees[1].tree = upper_named("two");
	closed_twice  = 0u;
	reason = import_layers(trees, 2u, NULL, 0u, image, sizeof image, detail, sizeof detail);
	check("a source of two layers is loaded", reason == NULL, detail);
	snprintf(detail, sizeof detail, "%u closes of a closed descriptor", closed_twice);
	check("its connection closed once", closed_twice == 0u, detail);
}

/* A directory its owner may not write, as Go's module cache makes them,
 * new with a file in it, and one an earlier container left. */
static void directories_read_only(void)
{
	const char *upper = upper_named("readonly");
	char        path[2 * PATH_MAX];
	struct stat there;
	long        code;

	begin();
	changed("/mod", 1);
	changed("/mod/file", 1);
	changed("/mod/old", 1);
	changed("/other", 1);
	entry("mod/", '5', 0555u, NULL);
	entry("mod/file", '0', 0444u, "module");
	entry("mod/old", '0', 0444u, "old");
	entry("other", '0', 0644u, "other");
	code = keep(upper);
	check("an upper with a read-only directory is kept", code == 0, logged);
	check("with the file in it", holds(upper, "mod/file", "module"), logged);
	check("and what comes after it", holds(upper, "other", "other"), logged);
	snprintf(path, sizeof path, "%s/mod", upper);
	check("the directory read-only still", stat(path, &there) == 0 &&
	      (there.st_mode & 07777u) == 0555u, logged);

	/* The next container, on that upper: a file in it changed, one gone. */
	begin();
	changed("/mod", 0);
	changed("/mod/file", 0);
	changed("/mod/old", 2);
	entry("mod/", '5', 0555u, NULL);
	entry("mod/file", '0', 0444u, "changed");
	code = keep(upper);
	check("a second container's writes there are kept", code == 0, logged);
	check("its file changed", holds(upper, "mod/file", "changed"), logged);
	check("its other file deleted", whiteout(upper, "mod/old"), logged);
	check("the directory read-only after it", stat(path, &there) == 0 &&
	      (there.st_mode & 07777u) == 0555u, logged);

	/* And a third's, which deletes the directory whole. */
	begin();
	changed("/mod", 2);
	code = keep(upper);
	check("the read-only directory deleted", code == 0 && whiteout(upper, "mod"), logged);
	chmod(path, 0755);
}

/* A directory an earlier container deleted, made again by this one: the
 * daemon, whose image has no such directory, lists nothing as deleted. */
static void made_again(void)
{
	const char *upper = upper_named("again");
	char        path[2 * PATH_MAX];
	char        opaque[2] = "";
	long        code;

	begin();
	changed("/data", 2);
	changed("/new", 1);
	entry("new/", '5', 0755u, NULL);
	code = keep(upper);
	check("a deleted directory is a whiteout", code == 0 && whiteout(upper, "data"), logged);
	snprintf(path, sizeof path, "%s/new", upper);
	check("one made where nothing was is not opaque",
	      getxattr(path, "user.overlay.opaque", opaque, sizeof opaque) < 0, logged);

	begin();
	changed("/data", 1);
	changed("/data/mine", 1);
	entry("data/", '5', 0755u, NULL);
	entry("data/mine", '0', 0644u, "mine");
	code = keep(upper);
	check("made again, it has what is new", code == 0 && holds(upper, "data/mine", "mine"), logged);
	snprintf(path, sizeof path, "%s/data", upper);
	check("and hides what the layers below have there",
	      getxattr(path, "user.overlay.opaque", opaque, sizeof opaque) == 1 && opaque[0] == 'y',
	      "not opaque");
}

/* A file past 8 GiB, whose size the daemon's tar gives in a pax record and
 * as 0 in its header; a short one here, its header the same. */
static void size_in_pax(void)
{
	const char  *upper = upper_named("size");
	char         path[PATH_MAX + 64];
	char         detail[512] = "";
	hull_machine m;
	struct stat  there;
	size_t       at;
	long         code;
	int          from[2];
	int          to;

	begin();
	changed("/big", 1);
	changed("/after", 1);
	entry("PaxHeaders.0/big", 'x', 0644u, "13 size=1024\n");
	at = export.length;
	{
		char data[1025];

		memset(data, 0, sizeof data);
		memset(data, 'x', 1024u);
		memset(data, 0, 512u);      /* a block of zeroes, as at a tar's end */
		tar_entry(&export, "big", 0644u, '0', data, 1024u);
		memcpy(export.data + at + 124u, "00000000000", 11u);
	}
	entry("after", '0', 0644u, "after");
	code = keep(upper);
	check("an upper of a file with its size in pax is kept", code == 0, logged);
	snprintf(path, sizeof path, "%s/big", upper);
	check("the file whole", stat(path, &there) == 0 && there.st_size == 1024, logged);
	check("and what comes after it", holds(upper, "after", "after"), logged);

	memset(&m, 0, sizeof m);
	snprintf(path, sizeof path, "%s/size.tar", root);
	to = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (to < 0 || pipe(from) != 0 ||
	    write(from[1], export.data, export.length) != (ssize_t)export.length)
		exit(1);
	close(from[1]);
	export_filtered(&m, from[0], to, detail, sizeof detail);
	check("an export of it is taken", detail[0] == '\0', detail);
	check("and is as long as the daemon's", fstat(to, &there) == 0 &&
	      (size_t)there.st_size == export.length, "cut short");
	close(from[0]);
	close(to);
}

/* A layer's tar of 9 GiB, in the header of the tar that loads it. */
static void layer_past_8_gib(void)
{
	uint8_t block[512];
	int     ends[2];

	if (pipe(ends) != 0)
		exit(1);
	check("a large layer's header is written", save_header(ends[1], "0/layer.tar", 9ull << 30) == 0 &&
	      read(ends[0], block, sizeof block) == (ssize_t)sizeof block, strerror(errno));
	check("with the layer's size", tar_number(block + 124, 12u) == 9ull << 30, "another size");
	close(ends[0]);
	close(ends[1]);
}

/* A workload that wrote and deleted much: 40000 files of a lower layer
 * deleted one by one, a list past a megabyte. */
static void many_changes(void)
{
	const char     *upper = upper_named("many");
	struct timespec from;
	struct timespec to;
	char            name[64];
	long            code;

	begin();
	for (unsigned i = 0u; i < 40000u; i++) {
		snprintf(name, sizeof name, "/deep/down/file%05u", i);
		changed(name, 2);
	}
	changed("/deep", 0);
	changed("/deep/down", 0);
	entry("deep/", '5', 0755u, NULL);
	entry("deep/down/", '5', 0755u, NULL);
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &from);
	code = keep(upper);
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &to);
	check("a container's long list of changes is taken", code == 0, logged);
	check("the first deletion", whiteout(upper, "deep/down/file00000"), logged);
	check("and the last", whiteout(upper, "deep/down/file39999"), logged);
	snprintf(name, sizeof name, "%ld s", (long)(to.tv_sec - from.tv_sec));
	check("in time that grows as the list does", to.tv_sec - from.tv_sec < 8, name);
}

int main(void)
{
	const char        *build = getenv("BUILD_DIR");
	struct sockaddr_un address = { .sun_family = AF_UNIX, .sun_path = "daemon.sock" };
	char               clear[PATH_MAX + 64];
	pthread_t          daemon;
	int                listener;

	alarm(120);
	signal(SIGPIPE, SIG_IGN);
	umask(022);
	snprintf(clear, sizeof clear, "%s/test/docker_fault", build != NULL ? build : "build");
	upper_clear(AT_FDCWD, clear);
	if (mkdir(clear, 0755) != 0 || chdir(clear) != 0 || getcwd(root, sizeof root) == NULL ||
	    (listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0 ||
	    bind(listener, (struct sockaddr *)&address, sizeof address) != 0 ||
	    listen(listener, 8) != 0 || setenv("DOCKER_HOST", "unix://daemon.sock", 1) != 0 ||
	    pthread_create(&daemon, NULL, daemon_thread, &listener) != 0) {
		printf("docker_fault: %s: %s\n", clear, strerror(errno));
		return 1;
	}
	hull_engine_docker(&test_host);
	names_escaped();
	loaded_once();
	directories_read_only();
	made_again();
	size_in_pax();
	layer_past_8_gib();
	many_changes();
	shutdown(listener, SHUT_RDWR);
	pthread_join(daemon, NULL);
	close(listener);
	free(changes.data);
	free(export.data);
	printf("docker_fault: %u cases, %u failed\n", cases, failures);
	if (chdir("/") == 0)
		upper_clear(AT_FDCWD, root);
	if (access(root, F_OK) == 0) {
		printf("docker_fault: %s is not cleared\n", root);
		return 1;
	}
	return failures == 0 ? 0 : 1;
}
