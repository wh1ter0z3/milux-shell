// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-pinctl: root helper behind milux-settings' "PIN" page (socket-activated, one instance per connection,
 * the connection on stdin/stdout; the caller is identified by SO_PEERCRED, never by what it sends).
 *
 * Requests (one line):
 *   STATUS                 -> "OK encrypted=<0|1> setup=<idle|staged|running|failed> pinset=<0|1>"
 *   CHANGE <old> <new>     check the old PIN (PAM, as root), re-wrap the fscrypt PIN protector of the home
 *                          (fscrypt metadata change-passphrase), then set the login password to the new PIN.
 *                          The protector is changed first and changed back if the password can't be set.
 *   INIT <new>             first run of a fresh image: set the first PIN without an old one. Only while
 *                          /etc/milux/pin-unset exists (written at image build, holding the user name; the image's
 *                          login password is random and known to nobody) and names this user; removes it.
 *   SETUP <new>            first run: encrypt the home with this PIN. Only when the home is not encrypted yet and
 *                          a recovery passphrase was staged by the administrator (milux-encrypt-home --stage).
 *                          Starts milux-encrypt-home in its own unit (it ends the user's session).
 * Replies: "OK ..." or "ERR <code> <text>"; codes: wrong, lockout <s>, invalid, busy, fail.
 * Wrong old PINs are rate limited per user (5 free, then 30 s doubling to 15 min), state in /run/milux-pinctl.
 */
#define _GNU_SOURCE
#include <crypt.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <security/pam_appl.h>

#define STATE_DIR "/run/milux-pinctl"
#define CONF_DIR "/etc/milux/fscrypt"
#define PIN_UNSET "/etc/milux/pin-unset"
#define PIN_MIN 4
#define PIN_MAX 8

static char user[64];
static uid_t uid;

static void reply(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

static int valid_pin(const char *p)
{
	size_t n = strlen(p);
	if (n < PIN_MIN || n > PIN_MAX) return 0;
	for (; *p; p++) if (*p < '0' || *p > '9') return 0;
	return 1;
}

/* ---------- rate limit ---------- */
static void fails_path(char *p, size_t n) { snprintf(p, n, STATE_DIR "/%u.fails", (unsigned)uid); }

static void load_fails(int *fails, time_t *until)
{
	char p[128];
	fails_path(p, sizeof p);
	*fails = 0; *until = 0;
	FILE *f = fopen(p, "re");
	if (!f) return;
	long long u = 0;
	if (fscanf(f, "%d %lld", fails, &u) != 2) *fails = 0, u = 0;
	*until = (time_t)u;
	fclose(f);
}

static void save_fails(int fails, time_t until)
{
	char p[128];
	fails_path(p, sizeof p);
	if (!fails) { unlink(p); return; }
	FILE *f = fopen(p, "we");
	if (!f) return;
	fprintf(f, "%d %lld\n", fails, (long long)until);
	fclose(f);
}

/* ---------- PAM check as root (pam_unix reads the shadow file directly) ---------- */
static int conv_fn(int n, const struct pam_message **msg, struct pam_response **resp, void *data)
{
	struct pam_response *r = calloc(n, sizeof *r);
	if (!r) return PAM_BUF_ERR;
	for (int i = 0; i < n; i++)
		if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF || msg[i]->msg_style == PAM_PROMPT_ECHO_ON)
			r[i].resp = strdup((const char *)data);
	*resp = r;
	return PAM_SUCCESS;
}

static int check_pin(const char *pin)
{
	struct pam_conv c = { conv_fn, (void *)pin };
	pam_handle_t *h = NULL;
	if (pam_start("milux-lock", user, &c, &h) != PAM_SUCCESS) return -1;
	int rc = pam_authenticate(h, PAM_SILENT);
	pam_end(h, rc);
	return rc == PAM_SUCCESS ? 0 : 1;
}

/* ---------- running helpers with secrets on stdin ---------- */
static int run_input(const char *input, char *out, size_t outn, char *const argv[])
{
	int in[2], o[2];
	if (pipe2(in, O_CLOEXEC) < 0) return -1;
	if (pipe2(o, O_CLOEXEC) < 0) { close(in[0]); close(in[1]); return -1; }
	pid_t pid = fork();
	if (pid < 0) return -1;
	if (pid == 0) {
		dup2(in[0], 0);
		dup2(o[1], 1);
		dup2(o[1], 2);
		execv(argv[0], argv);
		_exit(127);
	}
	close(in[0]); close(o[1]);
	signal(SIGPIPE, SIG_IGN);
	size_t len = strlen(input);
	if (len) (void)!write(in[1], input, len);
	close(in[1]);
	size_t k = 0;
	ssize_t r;
	char tmp[512];
	while ((r = read(o[0], tmp, sizeof tmp)) > 0)
		for (ssize_t i = 0; i < r; i++) if (out && k + 1 < outn) out[k++] = tmp[i];
	if (out) out[k] = 0;
	close(o[0]);
	int st;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR) ;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* key=value from /etc/milux/fscrypt/<user>.conf */
static int conf_get(const char *key, char *out, size_t n)
{
	char p[128], line[256];
	snprintf(p, sizeof p, CONF_DIR "/%s.conf", user);
	FILE *f = fopen(p, "re");
	out[0] = 0;
	if (!f) return 0;
	size_t kl = strlen(key);
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		if (!strncmp(line, key, kl) && line[kl] == '=') { snprintf(out, n, "%s", line + kl + 1); break; }
	}
	fclose(f);
	return out[0] != 0;
}

static int encrypted(void)
{
	char p[128];
	snprintf(p, sizeof p, CONF_DIR "/%s.conf", user);
	return access(p, F_OK) == 0;
}

/* the first-run PIN is still to be chosen: PIN_UNSET exists and names this user (or nobody) */
static int pin_unset(void)
{
	char line[96] = "";
	FILE *f = fopen(PIN_UNSET, "re");
	if (!f) return 0;
	if (!fgets(line, sizeof line, f)) line[0] = 0;
	fclose(f);
	line[strcspn(line, " \t\r\n")] = 0;
	return !line[0] || !strcmp(line, user);
}

static int fscrypt_rewrap(const char *prot, const char *from, const char *to, char *err, size_t n)
{
	char arg[96], input[64];
	snprintf(arg, sizeof arg, "--protector=/:%s", prot);
	snprintf(input, sizeof input, "%s\n%s\n", from, to);
	char *const argv[] = { "/usr/bin/fscrypt", "metadata", "change-passphrase", arg, "--quiet", NULL };
	int rc = run_input(input, err, n, argv);
	explicit_bzero(input, sizeof input);
	return rc;
}

static int set_password(const char *pin, char *err, size_t n)
{
	static const char b64[] = "./0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
	unsigned char rnd[16];
	if (getrandom(rnd, sizeof rnd, 0) != sizeof rnd) { snprintf(err, n, "no randomness"); return -1; }
	char salt[32] = "$6$";
	for (int i = 0; i < 16; i++) salt[3 + i] = b64[rnd[i] & 63];
	salt[19] = '$'; salt[20] = 0;
	struct crypt_data cd;
	memset(&cd, 0, sizeof cd);
	const char *hash = crypt_r(pin, salt, &cd);
	if (!hash || hash[0] != '$') { snprintf(err, n, "crypt failed"); return -1; }
	char input[256];
	snprintf(input, sizeof input, "%s:%s\n", user, hash);
	char *const argv[] = { "/usr/sbin/chpasswd", "-e", NULL };
	int rc = run_input(input, err, n, argv);
	explicit_bzero(&cd, sizeof cd);
	return rc;
}

static void do_change(char *old, char *new)
{
	int fails;
	time_t until;
	load_fails(&fails, &until);
	time_t now = time(NULL);
	if (until > now) { reply("ERR lockout %ld", (long)(until - now)); return; }
	if (!valid_pin(new)) { reply("ERR invalid The new PIN must have %d to %d digits", PIN_MIN, PIN_MAX); return; }
	int c = check_pin(old);
	if (c < 0) { reply("ERR fail PAM error"); return; }
	if (c) {
		fails++;
		if (fails >= 5) {
			long secs = 30L << (fails - 5 < 5 ? fails - 5 : 5);
			if (secs > 900) secs = 900;
			until = now + secs;
		}
		save_fails(fails, until);
		if (until > now) reply("ERR lockout %ld", (long)(until - now));
		else reply("ERR wrong The current PIN is wrong");
		return;
	}
	save_fails(0, 0);
	char err[1024] = "", prot[64];
	int enc = encrypted();
	if (enc) {
		if (!conf_get("PIN_PROTECTOR", prot, sizeof prot)) { reply("ERR fail No PIN protector in " CONF_DIR "/%s.conf", user); return; }
		if (fscrypt_rewrap(prot, old, new, err, sizeof err)) {
			err[strcspn(err, "\n")] = 0;
			fprintf(stderr, "milux-pinctl: fscrypt change-passphrase failed for %s: %s\n", user, err);
			reply("ERR fail Could not change the encryption PIN: %.200s", err);
			return;
		}
	}
	if (set_password(new, err, sizeof err)) {
		err[strcspn(err, "\n")] = 0;
		fprintf(stderr, "milux-pinctl: chpasswd failed for %s: %s\n", user, err);
		if (enc) {
			char err2[512];
			if (fscrypt_rewrap(prot, new, old, err2, sizeof err2))
				fprintf(stderr, "milux-pinctl: ROLLBACK of the fscrypt PIN failed for %s: %s\n", user, err2);
		}
		reply("ERR fail Could not set the PIN: %.200s", err);
		return;
	}
	if (pin_unset()) unlink(PIN_UNSET);
	fprintf(stderr, "milux-pinctl: PIN changed for %s%s\n", user, enc ? " (password and fscrypt protector)" : "");
	reply("OK");
}

static void do_init(char *new)
{
	if (!pin_unset()) { reply("ERR invalid A PIN is already set; use Change PIN"); return; }
	if (encrypted()) { reply("ERR invalid Your files are already encrypted; use Change PIN"); return; }
	if (!valid_pin(new)) { reply("ERR invalid The PIN must have %d to %d digits", PIN_MIN, PIN_MAX); return; }
	char err[1024] = "";
	if (set_password(new, err, sizeof err)) {
		err[strcspn(err, "\n")] = 0;
		fprintf(stderr, "milux-pinctl: chpasswd failed for %s: %s\n", user, err);
		reply("ERR fail Could not set the PIN: %.200s", err);
		return;
	}
	if (unlink(PIN_UNSET) && errno != ENOENT) fprintf(stderr, "milux-pinctl: cannot remove " PIN_UNSET ": %s\n", strerror(errno));
	fprintf(stderr, "milux-pinctl: first PIN set for %s\n", user);
	reply("OK");
}

static const char *setup_state(void)
{
	char p[128];
	snprintf(p, sizeof p, STATE_DIR "/%s.recovery", user);
	int staged = access(p, F_OK) == 0;
	char out[64] = "";
	char unit[96];
	snprintf(unit, sizeof unit, "milux-encrypt-home-%s.service", user);
	char *const argv[] = { "/usr/bin/systemctl", "is-active", unit, NULL };
	run_input("", out, sizeof out, argv);
	if (!strncmp(out, "active", 6) || !strncmp(out, "activating", 10)) return "running";
	if (!strncmp(out, "failed", 6)) return "failed";
	return staged ? "staged" : "idle";
}

static void do_setup(char *new)
{
	if (encrypted()) { reply("ERR invalid Your files are already encrypted; use Change PIN"); return; }
	if (pin_unset()) { reply("ERR invalid Choose your PIN first"); return; }
	if (!valid_pin(new)) { reply("ERR invalid The PIN must have %d to %d digits", PIN_MIN, PIN_MAX); return; }
	const char *st = setup_state();
	if (!strcmp(st, "running")) { reply("ERR busy Encryption is already running"); return; }
	char rec[128];
	snprintf(rec, sizeof rec, STATE_DIR "/%s.recovery", user);
	if (access(rec, R_OK)) {
		reply("ERR invalid No recovery passphrase was prepared; ask your administrator (milux-encrypt-home --stage)");
		return;
	}
	char pinf[128];
	snprintf(pinf, sizeof pinf, STATE_DIR "/%s.newpin", user);
	int fd = open(pinf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0 || write(fd, new, strlen(new)) != (ssize_t)strlen(new) || write(fd, "\n", 1) != 1) {
		if (fd >= 0) close(fd);
		reply("ERR fail Cannot store the PIN for the encryption job");
		return;
	}
	close(fd);
	char unit[96], ua[96];
	snprintf(unit, sizeof unit, "--unit=milux-encrypt-home-%s", user);
	snprintf(ua, sizeof ua, "%s", user);
	char out[512];
	char *const argv[] = { "/usr/bin/systemd-run", "--no-block", "--collect", unit, "--property=KillMode=process",
		"/usr/sbin/milux-encrypt-home", "--yes", "--user", ua, "--pin-file", pinf, "--recovery-file", rec, NULL };
	if (run_input("", out, sizeof out, argv)) {
		out[strcspn(out, "\n")] = 0;
		unlink(pinf);
		reply("ERR fail Could not start the encryption: %.200s", out);
		return;
	}
	fprintf(stderr, "milux-pinctl: encryption of %s's home started\n", user);
	reply("OK started");
}

int main(void)
{
	struct ucred cr;
	socklen_t len = sizeof cr;
	if (getsockopt(0, SOL_SOCKET, SO_PEERCRED, &cr, &len) < 0) { fprintf(stderr, "milux-pinctl: not a unix socket\n"); return 1; }
	uid = cr.uid;
	struct passwd *pw = getpwuid(uid);
	if (!pw || uid == 0) { reply("ERR invalid unknown user"); return 1; }
	snprintf(user, sizeof user, "%s", pw->pw_name);
	for (const char *p = user; *p; p++)
		if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-' && *p != '.') { reply("ERR invalid bad user name"); return 1; }
	mkdir(STATE_DIR, 0700);

	alarm(120);
	char line[256];
	if (!fgets(line, sizeof line, stdin)) return 1;
	line[strcspn(line, "\r\n")] = 0;
	char *save = NULL, *cmd = strtok_r(line, " ", &save);
	if (!cmd) { reply("ERR invalid empty request"); return 1; }
	if (!strcmp(cmd, "STATUS")) {
		reply("OK encrypted=%d setup=%s pinset=%d", encrypted(), setup_state(), !pin_unset());
	} else if (!strcmp(cmd, "CHANGE")) {
		char *old = strtok_r(NULL, " ", &save), *new = strtok_r(NULL, " ", &save);
		if (!old || !new) reply("ERR invalid usage: CHANGE <old> <new>");
		else do_change(old, new);
	} else if (!strcmp(cmd, "INIT")) {
		char *new = strtok_r(NULL, " ", &save);
		if (!new) reply("ERR invalid usage: INIT <new>");
		else do_init(new);
	} else if (!strcmp(cmd, "SETUP")) {
		char *new = strtok_r(NULL, " ", &save);
		if (!new) reply("ERR invalid usage: SETUP <new>");
		else do_setup(new);
	} else reply("ERR invalid unknown request");
	explicit_bzero(line, sizeof line);
	return 0;
}
