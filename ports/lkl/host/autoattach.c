// SPDX-License-Identifier: GPL-2.0-or-later
//
// lkl-pci -a / -S: which PCI devices get Linux's driver, decided the way
// Linux decides it.
//
// Every device no SchOS driver has taken is matched, by its MODALIAS
// (pci:v...d...sv...sd...bc..sc..i..), against modules.alias: the PCI IDs of
// the drivers built into this LKL, as `lkl-pci -A` writes them at build time
// (/usr/lib/lkl/modules.alias). modprobe.d is read like modprobe reads it --
// /etc/modprobe.d, /run/modprobe.d, /usr/local/lib/modprobe.d,
// /lib/modprobe.d, /usr/lib/modprobe.d -- so a distribution's or the user's
// `options` and `blacklist` lines mean what they mean on Linux:
//
//   options r8169 aspm=0      becomes r8169.aspm=0 on Linux's command line
//   blacklist igb             the device is left alone
//   install igb /bin/false    so is this, the other common spelling
//
// The drivers are built in, not modules, so a blacklisted driver cannot be
// kept from binding inside LKL once it runs on the device: a device any
// blacklisted driver matches is not started at all.
//
// What gets started is what SchOS can use: Ethernet cards, as SchOS network
// interfaces (lkl-pci -N). A display or Wi-Fi match is listed but waits for
// its bridge (docs/plan/gpu.md, steps 5 and 6); gpu-probe runs amdgpu by hand.
//
// -S starts one Linux for all of them (lkl-pci -N with every address; patch
// 0007), 64 MB and 16 MB per device, its log in /var/log/lkl/linux.log, and
// stays to restart it if it crashes (three times within a minute, then it
// gives up). Exits 78, which schinit takes as "nothing here to run", when
// there is nothing to start.
//
// /etc/schos/drivers is the list of drivers this machine has installed --
// what `schdrv add` writes, and what has had its firmware downloaded. A
// matched driver that needs firmware and is not in it is pointed out.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "autoattach.h"
#include "pciuser.h"

#define MAXALIAS 8192
#define MAXMOD   256
#define MAXDEV   64

static struct { char *pat, *mod; } alias[MAXALIAS];
static int nalias;

static struct modconf {
	char name[64];
	int blacklisted;
	char opts[512];
} mods[MAXMOD];
static int nmods;

static void norm(char *s)
{
	for (; *s; s++)
		if (*s == '-')
			*s = '_';
}

static struct modconf *mod(const char *name, int create)
{
	char n[64];

	snprintf(n, sizeof n, "%s", name);
	norm(n);
	for (int i = 0; i < nmods; i++)
		if (!strcmp(mods[i].name, n))
			return &mods[i];
	if (!create || nmods == MAXMOD)
		return NULL;
	snprintf(mods[nmods].name, sizeof mods[nmods].name, "%s", n);
	return &mods[nmods++];
}

// Drivers that ask for firmware (modules.firmware, beside modules.alias), and
// the ones /etc/schos/drivers says are installed.
static char *needs_fw[MAXMOD], *installed[MAXMOD];
static int nneeds, ninstalled;

static int listed(char **set, int n, const char *name)
{
	for (int i = 0; i < n; i++)
		if (!strcmp(set[i], name))
			return 1;
	return 0;
}

static void load_names(const char *path, int field2, char **set, int *n)
{
	FILE *f = fopen(path, "r");
	char line[512], a[64], b[256];

	if (!f)
		return;
	while (fgets(line, sizeof line, f) && *n < MAXMOD) {
		if (line[0] == '#' || sscanf(line, "%63s %255s", a, b) < (field2 ? 2 : 1))
			continue;
		norm(a);
		if (!listed(set, *n, a))
			set[(*n)++] = strdup(a);
	}
	fclose(f);
}

static int load_aliases(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[512], pat[256], m[64];

	if (!f)
		return -1;
	while (fgets(line, sizeof line, f) && nalias < MAXALIAS)
		if (sscanf(line, "alias %255s %63s", pat, m) == 2) {
			norm(m);
			alias[nalias].pat = strdup(pat);
			alias[nalias].mod = strdup(m);
			nalias++;
		}
	fclose(f);
	return 0;
}

static void conf_line(char *l)
{
	char *kw = strtok(l, " \t\n"), *name = kw ? strtok(NULL, " \t\n") : NULL;
	struct modconf *m;

	if (!name)
		return;
	if (!strcmp(kw, "blacklist")) {
		if ((m = mod(name, 1)))
			m->blacklisted = 1;
	} else if (!strcmp(kw, "install")) {
		char *cmd = strtok(NULL, "\n");
		while (cmd && (*cmd == ' ' || *cmd == '\t'))
			cmd++;
		if (cmd && (!strncmp(cmd, "/bin/false", 10) ||
			    !strncmp(cmd, "/bin/true", 9) ||
			    !strncmp(cmd, "/usr/bin/false", 14) ||
			    !strncmp(cmd, "/usr/bin/true", 13)) && (m = mod(name, 1)))
			m->blacklisted = 1;
	} else if (!strcmp(kw, "options")) {
		char *o;
		if (!(m = mod(name, 1)))
			return;
		while ((o = strtok(NULL, " \t\n"))) {
			size_t l = strlen(m->opts);
			snprintf(m->opts + l, sizeof m->opts - l, " %s.%s", m->name, o);
		}
	}
}

// modprobe.d(5): files by name, the first directory with a name wins.
static void load_modprobe_d(void)
{
	static const char *dirs[] = { "/etc/modprobe.d", "/run/modprobe.d",
		"/usr/local/lib/modprobe.d", "/lib/modprobe.d", "/usr/lib/modprobe.d" };
	char seen[128][64];
	int nseen = 0;

	for (unsigned d = 0; d < sizeof dirs / sizeof *dirs; d++) {
		struct dirent **ents;
		int n = scandir(dirs[d], &ents, NULL, alphasort);
		for (int i = 0; i < n; i++) {
			const char *nm = ents[i]->d_name;
			size_t l = strlen(nm);
			int dup = 0;
			if (l < 6 || strcmp(nm + l - 5, ".conf"))
				goto next;
			for (int k = 0; k < nseen; k++)
				dup |= !strcmp(seen[k], nm);
			if (dup || nseen == 128)
				goto next;
			snprintf(seen[nseen++], sizeof seen[0], "%s", nm);

			char path[512], line[1024], acc[2048] = "";
			snprintf(path, sizeof path, "%s/%s", dirs[d], nm);
			FILE *f = fopen(path, "r");
			if (!f)
				goto next;
			while (fgets(line, sizeof line, f)) {
				char *h = strchr(line, '#');
				if (h)
					*h = 0;
				size_t ll = strlen(line);
				while (ll && (line[ll - 1] == '\n' || line[ll - 1] == ' '))
					line[--ll] = 0;
				int cont = ll && line[ll - 1] == '\\';
				if (cont)
					line[--ll] = 0;
				strncat(acc, line, sizeof acc - strlen(acc) - 2);
				strcat(acc, " ");
				if (!cont) {
					conf_line(acc);
					acc[0] = 0;
				}
			}
			fclose(f);
		next:
			free(ents[i]);
		}
		if (n >= 0)
			free(ents);
	}
}

struct dev {
	struct pciuser_info in;
	char modalias[96], addr[16];
	const char *mod;          // the driver, if one matched and may run
	const char *why;          // why it is not started, if it is not
};

static unsigned int cfg(int fd, int index, int off)
{
	struct pciuser_cfg c = { .index = index, .offset = off };
	return ioctl(fd, PCIIOC_CFG, &c) < 0 ? 0xFFFFFFFF : c.value;
}

static void match(struct dev *d)
{
	const char *first = NULL, *black = NULL;

	for (int i = 0; i < nalias; i++) {
		if (fnmatch(alias[i].pat, d->modalias, 0))
			continue;
		struct modconf *m = mod(alias[i].mod, 0);
		if (m && m->blacklisted)
			black = alias[i].mod;
		else if (!first)
			first = alias[i].mod;
	}
	if (black) {
		static char why[96];
		snprintf(why, sizeof why, "blacklisted (%s), in modprobe.d", black);
		d->why = why;
		d->mod = black;
		return;
	}
	d->mod = first;
	if (!first)
		return;
	switch (d->in.class) {
	case 0x02:
		if (d->in.subclass == 0x00)
			return;                   // Ethernet: started
		d->why = "Wi-Fi waits for its bridge (docs/plan/gpu.md, step 6)";
		return;
	case 0x03:
		d->why = "the display waits for its bridge (docs/plan/gpu.md, step 5); "
			 "gpu-probe runs it by hand";
		return;
	default:
		d->why = "no SchOS bridge for this class of device";
	}
}

// One Linux for every device it is started on (patch 0007): RAM is the one
// cost that grows with the number of Linuxes, and a NIC's rings are a few MB,
// so 64 MB and 16 MB more for each device -- not a whole Linux per card.
#define LKL_MB_BASE 64
#define LKL_MB_PER  16

static int spawn(struct dev **run, int nrun, const char *self, time_t *started)
{
	static char devlist[512], mem[16], opts[4096];
	char *argv[256];
	int argc = 0;
	pid_t pid;

	devlist[0] = opts[0] = 0;
	for (int i = 0; i < nrun; i++) {
		size_t l = strlen(devlist);
		snprintf(devlist + l, sizeof devlist - l, "%s%s", i ? "," : "",
			 run[i]->addr);
		// A driver's options once, however many of its cards there are.
		int seen = 0;
		for (int k = 0; k < i; k++)
			seen |= !strcmp(run[k]->mod, run[i]->mod);
		struct modconf *m = mod(run[i]->mod, 0);
		if (m && !seen) {
			l = strlen(opts);
			snprintf(opts + l, sizeof opts - l, "%s", m->opts);
		}
	}
	snprintf(mem, sizeof mem, "%d", LKL_MB_BASE + LKL_MB_PER * nrun);
	mkdir("/var/log/lkl", 0755);
	argv[argc++] = "lkl-pci";
	argv[argc++] = "-N";
	argv[argc++] = "-t";
	argv[argc++] = "0";
	argv[argc++] = "-m";
	argv[argc++] = mem;
	argv[argc++] = devlist;
	for (char *o = strtok(opts, " "); o && argc < 254; o = strtok(NULL, " "))
		argv[argc++] = o;
	argv[argc] = NULL;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		int fd = open("/var/log/lkl/linux.log",
			      O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
		if (fd >= 0) {
			dup2(fd, 1);
			dup2(fd, 2);
		}
		execv(self, argv);
		fprintf(stderr, "lkl-pci: %s: %s\n", self, strerror(errno));
		_exit(127);
	}
	*started = time(NULL);
	printf("lkl-pci: started one Linux (pid %d, %s MB) for %s, log "
	       "/var/log/lkl/linux.log\n", (int)pid, mem, devlist);
	return pid;
}

static struct dev devs[MAXDEV];

// Match every device, printing what is decided. The number listed, or -1.
static int scan(const char *aliasfile)
{
	int fd, n = 0, nd = 0;

	nmods = 0;                // modprobe.d and the list, read afresh
	ninstalled = 0;
	load_modprobe_d();
	{
		char fw[512];
		const char *sl = strrchr(aliasfile, '/');
		snprintf(fw, sizeof fw, "%.*s/modules.firmware",
			 sl ? (int)(sl - aliasfile) : 1, sl ? aliasfile : ".");
		load_names(fw, 1, needs_fw, &nneeds);
		load_names("/etc/schos/drivers", 0, installed, &ninstalled);
	}
	fd = open("/dev/pci", O_RDWR | O_CLOEXEC);
	if (fd < 0 || ioctl(fd, PCIIOC_COUNT, &n) < 0) {
		fprintf(stderr, "lkl-pci: /dev/pci: %s\n", strerror(errno));
		return 1;
	}
	printf("lkl-pci: %d drivers' PCI IDs from %s\n", nalias, aliasfile);
	for (int i = 0; i < n && nd < MAXDEV; i++) {
		struct dev *d = &devs[nd];
		memset(d, 0, sizeof *d);
		d->in.index = i;
		if (ioctl(fd, PCIIOC_INFO, &d->in) < 0 ||
		    (d->in.driver[0] && !d->in.claimed) || d->in.func != 0)
			continue;         // SchOS's, or a function LKL can't reach
		unsigned int ss = cfg(fd, i, 0x2C);
		snprintf(d->addr, sizeof d->addr, "%02x:%02x.%x", d->in.bus,
			 d->in.slot, d->in.func);
		snprintf(d->modalias, sizeof d->modalias,
			 "pci:v%08Xd%08Xsv%08Xsd%08Xbc%02Xsc%02Xi%02X",
			 d->in.vendor, d->in.device, ss & 0xFFFF, ss >> 16,
			 d->in.class, d->in.subclass, d->in.prog_if);
		match(d);
		if (!d->mod)
			continue;
		// Listed with what it would get, but a process has it already:
		// the driver running, most likely (-a while -S runs).
		if (d->in.claimed && !d->why)
			d->why = "a process has it already";
		struct modconf *m = mod(d->mod, 0);
		printf("lkl-pci: %s %04x:%04x class %02x%02x: %s%s%s%s%s\n",
		       d->addr, d->in.vendor, d->in.device, d->in.class,
		       d->in.subclass, d->mod,
		       m && m->opts[0] ? ", with" : "", m ? m->opts : "",
		       d->why ? " -- not started: " : "", d->why ? d->why : "");
		if (listed(needs_fw, nneeds, d->mod) &&
		    !listed(installed, ninstalled, d->mod))
			printf("lkl-pci: %s needs firmware: schdrv add %s\n",
			       d->mod, d->mod);
		nd++;
	}
	close(fd);
	return nd;
}

static volatile sig_atomic_t rescan;
static volatile pid_t linux_pid;

// SIGHUP: look again. The Linux is stopped here rather than after wait()
// returns EINTR, so the rescan does not hang on whether the kernel restarts
// an interrupted wait: the wait ends because the child did.
static void on_hup(int sig)
{
	(void)sig;
	rescan = 1;
	if (linux_pid > 0)
		kill(linux_pid, SIGTERM);
}

int schos_auto(int start, const char *aliasfile, const char *self)
{
	struct sigaction sa;

	if (load_aliases(aliasfile) < 0) {
		fprintf(stderr, "lkl-pci: %s: %s\n", aliasfile, strerror(errno));
		return 1;
	}
	if (!start)
		return scan(aliasfile) < 0;

	// SIGHUP: look again -- schdrv sends it after changing what is
	// installed, and an edit to modprobe.d takes effect the same way.
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_hup;
	sigaction(SIGHUP, &sa, NULL);
	{
		// Where schdrv finds this process to send SIGHUP to.
		FILE *pf;
		mkdir("/run", 0755);
		if ((pf = fopen("/run/lkl-drivers.pid", "w"))) {
			fprintf(pf, "%d\n", (int)getpid());
			fclose(pf);
		}
	}
	signal(SIGPIPE, SIG_IGN);

	for (;;) {
		struct dev *run[MAXDEV];
		int nrun = 0, restarts = 0, nd;
		time_t started = 0;
		pid_t pid = 0;

		rescan = 0;
		if ((nd = scan(aliasfile)) < 0)
			return 1;
		for (int i = 0; i < nd; i++)
			if (!devs[i].why)
				run[nrun++] = &devs[i];
		if (nrun)
			linux_pid = pid = spawn(run, nrun, self, &started);
		else
			printf("lkl-pci: nothing to start; waiting for SIGHUP\n");

		while (!rescan) {
			int st;
			pid_t w = pid > 0 ? wait(&st) : (pause(), -1);
			if (w < 0 || w != pid)
				continue;          // a signal, most likely SIGHUP
			linux_pid = 0;
			if (rescan)
				break;
			printf("lkl-pci: Linux stopped, status %d%s\n",
			       WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st),
			       WIFSIGNALED(st) ? " (signal)" : "");
			pid = 0;
			if (time(NULL) - started > 60)
				restarts = 0;
			if (restarts++ >= 3) {
				printf("lkl-pci: giving up after 3 restarts; "
				       "SIGHUP tries again\n");
				continue;
			}
			sleep(5);
			if (!rescan)
				linux_pid = pid = spawn(run, nrun, self, &started);
		}
		// Rescan: Linux lets go of every device before they are matched
		// again, so a change of driver or options starts from nothing.
		if (linux_pid > 0) {
			int st;
			kill(linux_pid, SIGTERM);
			while (waitpid(linux_pid, &st, 0) < 0 && errno == EINTR)
				;
			linux_pid = 0;
		}
		printf("lkl-pci: SIGHUP: matching again\n");
		fflush(stdout);
	}
}
