// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 psigod
/* milux-pinctl: root helper behind milux-settings' "PIN" page (socket-activated, one instance per connection,
 * the connection on stdin/stdout; the caller is identified by SO_PEERCRED, never by what it sends).
 *
 * The user's secret is one of three types (Android-like): pin (4-16 digits), pattern (3x3 grid, 4-9 dots, no dot
 * twice, encoded as the dot numbers 1-9 in drawing order, e.g. "14789") or password (4-64 bytes, no control
 * characters, no leading/trailing space). The secret is the login password (pam_unix, sha512crypt with 100000
 * rounds; older 5000-round PIN hashes keep working) and, with file encryption, the fscrypt passphrase of the
 * secret protector. The type is public (the lock screen needs it): /etc/milux/lock-type/<user>, 0644; missing =
 * pin (images before r13). Requests with secrets of any type carry them hex-encoded (passwords may hold spaces).
 *
 * Requests (one line):
 *   STATUS                 -> "OK encrypted=<0|1> setup=<idle|staged|running|failed> pinset=<0|1> type=<pin|pattern|
 *                              password> files=<off|on|home|running|failed> unlocked=<0|1>"
 *   SET <type> <oldhex> <newhex>  change the secret and/or its type (checks the old one, re-wraps the fscrypt
 *                          secret protector, then sets the password; the protector is changed back on failure)
 *   INIT2 <type> <newhex>  INIT with a type
 *   UNLOCK <hex>           the lock screen accepted the secret: unlock the encrypted folders (milux-encrypt-files
 *                          --unlock). -> "OK unlocked" | "OK none" (no file encryption) | ERR
 *   FILES <hex>            turn on file encryption (Settings / first-run setup): checks the secret, makes a recovery
 *                          passphrase and starts milux-encrypt-files --enable in its own unit (the session keeps
 *                          running). -> "OK <recovery passphrase>" (shown once by Settings, never stored)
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
#define PIN_MAX 16
#define SEC_MAX 64
#define TYPE_DIR "/etc/milux/lock-type"
#define HASH_ROUNDS "100000"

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

static int valid_pattern(const char *p)
{
	size_t n = strlen(p);
	int seen[10] = { 0 };
	if (n < 4 || n > 9) return 0;
	for (; *p; p++) {
		if (*p < '1' || *p > '9' || seen[*p - '0']) return 0;
		seen[*p - '0'] = 1;
	}
	return 1;
}

static int valid_password(const char *p)
{
	size_t n = strlen(p);
	if (n < 4 || n > SEC_MAX || p[0] == ' ' || p[n - 1] == ' ') return 0;
	for (; *p; p++) if ((unsigned char)*p < 0x20 || *p == 0x7f) return 0;
	return 1;
}

static int valid_type(const char *t) { return !strcmp(t, "pin") || !strcmp(t, "pattern") || !strcmp(t, "password"); }

/* NULL = fine, else why not */
static const char *check_secret(const char *type, const char *s)
{
	if (!strcmp(type, "pin")) return valid_pin(s) ? NULL : "The PIN must have 4 to 16 digits";
	if (!strcmp(type, "pattern")) return valid_pattern(s) ? NULL : "Connect at least 4 dots";
	if (!strcmp(type, "password")) return valid_password(s) ? NULL : "The password needs 4 to 64 characters, no spaces at the ends";
	return "Unknown lock type";
}

static int unhex(const char *h, char *out, size_t n)
{
	size_t l = strlen(h), k = 0;
	if (l % 2 || l / 2 >= n) return -1;
	for (size_t i = 0; i < l; i += 2) {
		int v = 0;
		for (int j = 0; j < 2; j++) {
			char c = h[i + j];
			v <<= 4;
			if (c >= '0' && c <= '9') v |= c - '0';
			else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
			else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
			else return -1;
		}
		if (!v) return -1;
		out[k++] = (char)v;
	}
	out[k] = 0;
	return 0;
}

static void get_type(char *out, size_t n)
{
	char p[128];
	snprintf(p, sizeof p, TYPE_DIR "/%s", user);
	snprintf(out, n, "pin");
	FILE *f = fopen(p, "re");
	if (!f) return;
	char b[32] = "";
	if (fgets(b, sizeof b, f)) {
		b[strcspn(b, " \t\r\n")] = 0;
		if (valid_type(b)) snprintf(out, n, "%s", b);
	}
	fclose(f);
}

static int set_type(const char *t)
{
	char p[128], tmp[140];
	mkdir("/etc/milux", 0755);
	mkdir(TYPE_DIR, 0755);
	snprintf(p, sizeof p, TYPE_DIR "/%s", user);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "we");
	if (!f) return -1;
	fprintf(f, "%s\n", t);
	if (fclose(f) || chmod(tmp, 0644) || rename(tmp, p)) { unlink(tmp); return -1; }
	return 0;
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
	/* 100000 rounds (~0.2 s on the Tegra K1): the hash sits unencrypted on the root fs, so it is an offline
	 * oracle for the secret; more rounds slow that down (it stays far cheaper than fscrypt's argon2id) */
	char salt[48] = "$6$rounds=" HASH_ROUNDS "$";
	size_t sl = strlen(salt);
	for (int i = 0; i < 16; i++) salt[sl + i] = b64[rnd[i] & 63];
	salt[sl + 16] = '$'; salt[sl + 17] = 0;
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

/* 1 = locked out (replied), 0 = may try */
static int locked_out(void)
{
	int fails;
	time_t until;
	load_fails(&fails, &until);
	time_t now = time(NULL);
	if (until > now) { reply("ERR lockout %ld", (long)(until - now)); return 1; }
	return 0;
}

/* a wrong secret: count it (5 free, then 30 s doubling to 15 min) and reply */
static void wrong_secret(const char *what)
{
	int fails;
	time_t until;
	load_fails(&fails, &until);
	time_t now = time(NULL);
	fails++;
	if (fails >= 5) {
		long secs = 30L << (fails - 5 < 5 ? fails - 5 : 5);
		if (secs > 900) secs = 900;
		until = now + secs;
	}
	save_fails(fails, until);
	if (until > now) reply("ERR lockout %ld", (long)(until - now));
	else reply("ERR wrong %s", what);
}

/* check the current secret with PAM, counting failures; 0 = right (replied otherwise) */
static int verify_secret(const char *s, const char *what)
{
	if (locked_out()) return -1;
	int c = check_pin(s);
	if (c < 0) { reply("ERR fail PAM error"); return -1; }
	if (c) { wrong_secret(what); return -1; }
	save_fails(0, 0);
	return 0;
}

static void do_set(const char *type, const char *old, const char *new)
{
	const char *why = check_secret(type, new);
	if (why) { reply("ERR invalid %s", why); return; }
	if (verify_secret(old, "The current PIN, pattern or password is wrong")) return;
	char err[1024] = "", prot[64];
	int enc = encrypted();
	if (enc) {
		if (!conf_get("PIN_PROTECTOR", prot, sizeof prot)) { reply("ERR fail No PIN protector in " CONF_DIR "/%s.conf", user); return; }
		if (fscrypt_rewrap(prot, old, new, err, sizeof err)) {
			err[strcspn(err, "\n")] = 0;
			fprintf(stderr, "milux-pinctl: fscrypt change-passphrase failed for %s: %s\n", user, err);
			reply("ERR fail Could not re-wrap the encryption key: %.200s", err);
			return;
		}
	}
	if (set_password(new, err, sizeof err)) {
		err[strcspn(err, "\n")] = 0;
		fprintf(stderr, "milux-pinctl: chpasswd failed for %s: %s\n", user, err);
		if (enc) {
			char err2[512];
			if (fscrypt_rewrap(prot, new, old, err2, sizeof err2))
				fprintf(stderr, "milux-pinctl: ROLLBACK of the fscrypt protector failed for %s: %s\n", user, err2);
		}
		reply("ERR fail Could not set the new secret: %.200s", err);
		return;
	}
	if (set_type(type)) fprintf(stderr, "milux-pinctl: cannot write " TYPE_DIR "/%s\n", user);
	if (pin_unset()) unlink(PIN_UNSET);
	fprintf(stderr, "milux-pinctl: secret changed for %s, type %s%s\n", user, type, enc ? " (password and fscrypt protector)" : "");
	reply("OK");
}

static void do_change(char *old, char *new) { do_set("pin", old, new); }

static void do_init(const char *type, const char *new)
{
	if (!pin_unset()) { reply("ERR invalid A PIN is already set; use Change PIN"); return; }
	if (encrypted()) { reply("ERR invalid Your files are already encrypted; use Change PIN"); return; }
	const char *why = check_secret(type, new);
	if (why) { reply("ERR invalid %s", why); return; }
	char err[1024] = "";
	if (set_password(new, err, sizeof err)) {
		err[strcspn(err, "\n")] = 0;
		fprintf(stderr, "milux-pinctl: chpasswd failed for %s: %s\n", user, err);
		reply("ERR fail Could not set the PIN: %.200s", err);
		return;
	}
	if (set_type(type)) fprintf(stderr, "milux-pinctl: cannot write " TYPE_DIR "/%s\n", user);
	if (unlink(PIN_UNSET) && errno != ENOENT) fprintf(stderr, "milux-pinctl: cannot remove " PIN_UNSET ": %s\n", strerror(errno));
	fprintf(stderr, "milux-pinctl: first secret set for %s (%s)\n", user, type);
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

/* ---------- file encryption (milux-encrypt-files) ---------- */
static int files_mode(void)
{
	char m[16];
	return encrypted() && conf_get("MODE", m, sizeof m) && !strcmp(m, "files");
}

static const char *unit_state(const char *prefix)
{
	char out[64] = "", unit[128];
	snprintf(unit, sizeof unit, "%s-%s.service", prefix, user);
	char *const argv[] = { "/usr/bin/systemctl", "is-active", unit, NULL };
	run_input("", out, sizeof out, argv);
	if (!strncmp(out, "active", 6) || !strncmp(out, "activating", 10)) return "running";
	if (!strncmp(out, "failed", 6)) return "failed";
	return "";
}

/* off | on | home | running | failed | partial (some folders skipped: no space) */
static const char *files_state(void)
{
	const char *u = unit_state("milux-encrypt-files");
	if (!strcmp(u, "running")) return u;
	char p[128], r[16] = "";
	snprintf(p, sizeof p, STATE_DIR "/%s.files-result", user);
	FILE *f = fopen(p, "re");
	if (f) { if (!fgets(r, sizeof r, f)) r[0] = 0; fclose(f); }
	if (!strncmp(r, "running", 7)) return "failed";     /* the job died without a word */
	if (encrypted()) return files_mode() ? (!strncmp(r, "partial", 7) || !strncmp(r, "failed", 6) ? "partial" : "on") : "home";
	if (!strncmp(r, "failed", 6) || !strcmp(u, "failed")) return "failed";
	return "off";
}

static int files_unlocked(void)
{
	if (!encrypted()) return 0;
	char ua[64];
	snprintf(ua, sizeof ua, "%s", user);
	char *const argv[] = { "/usr/sbin/milux-encrypt-files", "--is-unlocked", "--user", ua, NULL };
	return run_input("", NULL, 0, argv) == 0;
}

static void do_unlock(const char *s)
{
	if (!encrypted()) { reply("OK none"); return; }
	if (locked_out()) return;
	char ua[64], in[SEC_MAX + 2], out[512] = "";
	snprintf(ua, sizeof ua, "%s", user);
	snprintf(in, sizeof in, "%s\n", s);
	char *const argv[] = { "/usr/sbin/milux-encrypt-files", "--unlock", "--user", ua, NULL };
	int rc = run_input(in, out, sizeof out, argv);
	explicit_bzero(in, sizeof in);
	out[strcspn(out, "\n")] = 0;
	if (rc == 0) { save_fails(0, 0); reply("OK unlocked"); }
	else if (rc == 3) reply("OK none");
	else if (rc == 1) wrong_secret("This does not unlock your files");
	else { fprintf(stderr, "milux-pinctl: unlocking %s's files failed: %s\n", user, out); reply("ERR fail %.200s", out); }
}

/* recovery passphrase: 6 groups of 4 from 31 unambiguous characters (~119 bits) */
static int make_recovery(char *out, size_t n)
{
	static const char al[] = "abcdefghjkmnpqrstuvwxyz23456789";
	unsigned char r[64];
	size_t k = 0;
	if (n < 30 || getrandom(r, sizeof r, 0) != sizeof r) return -1;
	int got = 0;
	for (size_t i = 0; i < sizeof r && got < 24; i++) {
		if (r[i] >= 248) continue;                    /* 248 = 8 * 31: no modulo bias */
		if (got && got % 4 == 0) out[k++] = '-';
		out[k++] = al[r[i] % 31];
		got++;
	}
	out[k] = 0;
	explicit_bzero(r, sizeof r);
	return got == 24 ? 0 : -1;
}

static int write_secret_file(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) return -1;
	size_t l = strlen(s);
	int ok = write(fd, s, l) == (ssize_t)l && write(fd, "\n", 1) == 1;
	close(fd);
	return ok ? 0 : -1;
}

static void do_files(const char *s)
{
	if (pin_unset()) { reply("ERR invalid Choose your PIN first"); return; }
	if (encrypted()) { reply("ERR invalid Your files are already encrypted"); return; }
	if (!strcmp(unit_state("milux-encrypt-files"), "running")) { reply("ERR busy Encryption is already running"); return; }
	if (verify_secret(s, "The PIN, pattern or password is wrong")) return;
	char rec[40], secf[128], recf[128];
	if (make_recovery(rec, sizeof rec)) { reply("ERR fail No randomness"); return; }
	snprintf(secf, sizeof secf, STATE_DIR "/%s.files-secret", user);
	snprintf(recf, sizeof recf, STATE_DIR "/%s.files-recovery", user);
	if (write_secret_file(secf, s) || write_secret_file(recf, rec)) {
		unlink(secf); unlink(recf);
		reply("ERR fail Cannot store the secret for the encryption job");
		return;
	}
	char unit[96], ua[64], out[512];
	snprintf(unit, sizeof unit, "--unit=milux-encrypt-files-%s", user);
	snprintf(ua, sizeof ua, "%s", user);
	char *const argv[] = { "/usr/bin/systemd-run", "--no-block", "--collect", unit, "--property=KillMode=process",
		"/usr/sbin/milux-encrypt-files", "--enable", "--user", ua, "--secret-file", secf, "--recovery-file", recf, NULL };
	if (run_input("", out, sizeof out, argv)) {
		out[strcspn(out, "\n")] = 0;
		unlink(secf); unlink(recf);
		reply("ERR fail Could not start the encryption: %.200s", out);
		return;
	}
	fprintf(stderr, "milux-pinctl: file encryption of %s started\n", user);
	reply("OK %s", rec);
	explicit_bzero(rec, sizeof rec);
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
	char line[512];
	if (!fgets(line, sizeof line, stdin)) return 1;
	line[strcspn(line, "\r\n")] = 0;
	char *save = NULL, *cmd = strtok_r(line, " ", &save);
	if (!cmd) { reply("ERR invalid empty request"); return 1; }
	char t[16], a[SEC_MAX + 1], b[SEC_MAX + 1];
	if (!strcmp(cmd, "STATUS")) {
		get_type(t, sizeof t);
		reply("OK encrypted=%d setup=%s pinset=%d type=%s files=%s unlocked=%d", encrypted(), setup_state(), !pin_unset(),
			t, files_state(), files_unlocked());
	} else if (!strcmp(cmd, "SET")) {
		char *ty = strtok_r(NULL, " ", &save), *oh = strtok_r(NULL, " ", &save), *nh = strtok_r(NULL, " ", &save);
		if (!ty || !oh || !nh || !valid_type(ty) || unhex(oh, a, sizeof a) || unhex(nh, b, sizeof b))
			reply("ERR invalid usage: SET <pin|pattern|password> <oldhex> <newhex>");
		else do_set(ty, a, b);
	} else if (!strcmp(cmd, "INIT2")) {
		char *ty = strtok_r(NULL, " ", &save), *nh = strtok_r(NULL, " ", &save);
		if (!ty || !nh || !valid_type(ty) || unhex(nh, b, sizeof b)) reply("ERR invalid usage: INIT2 <type> <newhex>");
		else do_init(ty, b);
	} else if (!strcmp(cmd, "UNLOCK")) {
		char *h = strtok_r(NULL, " ", &save);
		if (!h || unhex(h, a, sizeof a)) reply("ERR invalid usage: UNLOCK <hex>");
		else do_unlock(a);
	} else if (!strcmp(cmd, "FILES")) {
		char *h = strtok_r(NULL, " ", &save);
		if (!h || unhex(h, a, sizeof a)) reply("ERR invalid usage: FILES <hex>");
		else do_files(a);
	} else if (!strcmp(cmd, "CHANGE")) {
		char *old = strtok_r(NULL, " ", &save), *new = strtok_r(NULL, " ", &save);
		if (!old || !new) reply("ERR invalid usage: CHANGE <old> <new>");
		else do_change(old, new);
	} else if (!strcmp(cmd, "INIT")) {
		char *new = strtok_r(NULL, " ", &save);
		if (!new) reply("ERR invalid usage: INIT <new>");
		else do_init("pin", new);
	} else if (!strcmp(cmd, "SETUP")) {
		char *new = strtok_r(NULL, " ", &save);
		if (!new) reply("ERR invalid usage: SETUP <new>");
		else do_setup(new);
	} else reply("ERR invalid unknown request");
	explicit_bzero(line, sizeof line);
	explicit_bzero(a, sizeof a);
	explicit_bzero(b, sizeof b);
	return 0;
}
