/*
 * launch_test.c -- what the vm engine hands a machine's programs, without
 * running qemu (engine/qemu.c, included for its own functions): a start
 * that fails before qemu keeps no descriptor of the core's, and the
 * cellular modem's program ends with a core that was killed. It writes in
 * $BUILD_DIR/test/launch and removes what it made; the modem's program is
 * this one, by /proc/self/exe, which listens nowhere and only says it is
 * there.
 */
#include "../engine/qemu.c"

static unsigned cases;
static unsigned failures;
static char     logged[1200];

static void check(const char *what, int held, const char *said)
{
	cases++;
	if (!held) {
		failures++;
		printf("launch: %s: failed: %s\n", what, said);
	}
}

static void on_log(hull_core *core, int level, const char *said)
{
	(void)core;
	(void)level;
	snprintf(logged, sizeof logged, "%s", said);
}

static const hull_host_ops test_host = { .struct_size = sizeof test_host, .log = on_log };

/* A machine as qemu_create begins one, in `dir`. */
static hull_machine *machine_in(const char *dir)
{
	hull_machine *m = calloc(1u, sizeof *m);

	if (m == NULL)
		exit(1);
	m->wire.fd = m->network = m->wake = m->pidfd = m->monitor = m->monitor_peer = m->agent_listen = -1;
	for (unsigned i = 0u; i < MAX_PORTS; i++)
		m->listeners[i] = -1;
	for (unsigned i = 0u; i < MAX_SEGMENTS; i++)
		m->segment_fd[i] = -1;
	for (unsigned i = 0u; i < MAX_LINES; i++)
		m->line_fd[i] = -1;
	m->no_network = 1;
	m->transport = 2;
	snprintf(m->dir, sizeof m->dir, "%s", dir);
	return m;
}

static unsigned open_descriptors(void)
{
	unsigned       count = 0u;
	DIR           *at = opendir("/proc/self/fd");
	struct dirent *entry;

	while (at != NULL && (entry = readdir(at)) != NULL)
		count += entry->d_name[0] != '.';
	if (at != NULL)
		closedir(at);
	return count;
}

/* No process left to this user: the modem's program cannot be forked, after
 * the agent's socket and the monitor's pair were made. */
static void test_modem_not_started(const char *dir)
{
	hull_machine *m = machine_in(dir);
	struct rlimit was;
	struct rlimit none;
	unsigned      before;
	unsigned      after;
	char          said[200];
	int           got;

	if (geteuid() == 0 || getrlimit(RLIMIT_NPROC, &was) != 0) {
		printf("launch: a modem not started, not tried: root has no limit of processes\n");
		free(m);
		return;
	}
	m->modem = 1;
	m->sleep = 1;
	before = open_descriptors();
	none = was;
	none.rlim_cur = 1u;
	setrlimit(RLIMIT_NPROC, &none);
	got = launch(m, "/nonexistent", "", 0, 0u);
	setrlimit(RLIMIT_NPROC, &was);
	after = open_descriptors();
	check("a modem that cannot be started ends the start", got == -2 &&
	      strstr(m->detail, "modem-device could not be started: ") != NULL, m->detail);
	check("and is on the core's log", strstr(logged, "modem-device") != NULL, logged);
	/* The monitor's own end is the machine's, released with it. */
	snprintf(said, sizeof said, "%u descriptors before, %u after, the monitor's own among them", before, after);
	check("and what qemu was to have is closed", m->monitor >= 0 && after == before + 1u, said);
	if (m->monitor >= 0)
		close(m->monitor);
	free(m);
}

/* The core killed, its modem's program goes with it; kept for the next core
 * by (on_disconnect keep), it stays. */
static void test_modem_ends(const char *dir, int keep)
{
	hull_machine *m = machine_in(dir);
	int           told[2];
	pid_t         core;
	pid_t         modem = 0;
	int           gone = 0;
	char          path[4300];

	m->modem = 1;
	m->keep = keep;
	if (pipe2(told, O_CLOEXEC) != 0)
		exit(1);
	if ((core = fork()) == 0) {
		if (start_modem(m) != 0 || write(told[1], &m->modem_pid, sizeof m->modem_pid) < 0)
			_exit(1);
		pause();
		_exit(0);
	}
	close(told[1]);
	if (read(told[0], &modem, sizeof modem) != (ssize_t)sizeof modem || modem <= 0) {
		check("the modem's program was started", 0, "no pid of it");
		modem = 0;
	}
	close(told[0]);
	kill(core, SIGKILL);
	waitpid(core, NULL, 0);
	/* Its new parent, this test, by PR_SET_CHILD_SUBREAPER, reaps it. */
	for (unsigned tries = 0u; modem > 0 && !gone && tries < (keep ? 20u : 500u); tries++) {
		struct timespec step = { 0, 10000000L };

		gone = waitpid(modem, NULL, WNOHANG) == modem;
		if (!gone)
			nanosleep(&step, NULL);
	}
	check(keep ? "a kept machine's modem outlives the core" : "a modem ends with a core that was killed",
	      modem > 0 && gone == !keep, gone ? "it ended" : "it was still running");
	if (modem > 0 && !gone) {
		kill(modem, SIGKILL);
		waitpid(modem, NULL, 0);
	}
	snprintf(path, sizeof path, "%s/modem.log", dir);
	unlink(path);
	snprintf(path, sizeof path, "%s/modem.sock", dir);
	unlink(path);
	free(m);
}

int main(int argc, char **argv)
{
	const char *build = getenv("BUILD_DIR");
	char        dir[4000];

	/* The modem's program: there until it is ended, a minute at most. */
	if (argc > 2 && strcmp(argv[1], "modem-device") == 0) {
		int fd = open(argv[2], O_WRONLY | O_CREAT | O_CLOEXEC, 0600);

		if (fd >= 0)
			close(fd);
		sleep(60u);
		return 0;
	}
	if (build == NULL) {
		printf("launch: BUILD_DIR names no directory\n");
		return 1;
	}
	host = &test_host;
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	/* A run that was killed left its own. */
	snprintf(dir, sizeof dir, "%.3000s/test/launch/agent.sock", build);
	unlink(dir);
	snprintf(dir, sizeof dir, "%.3000s/test/launch", build);
	mkdir(dir, 0700);
	test_modem_not_started(dir);
	test_modem_ends(dir, 0);
	test_modem_ends(dir, 1);
	snprintf(dir, sizeof dir, "%.3000s/test/launch/agent.sock", build);
	unlink(dir);
	snprintf(dir, sizeof dir, "%.3000s/test/launch", build);
	check("nothing is left behind", rmdir(dir) == 0, strerror(errno));
	printf("launch: %u cases, %u failed\n", cases, failures);
	return failures != 0u;
}
