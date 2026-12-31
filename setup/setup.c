/* PS2Recomp Plus setup (experimental): builds a game folder from the player's own disc image, for any game.
 * It does the repetitive part of a new recompilation and says which step stopped, so the rest can be fixed:
 *   1. reads the disc image and the boot program it names in SYSTEM.CNF
 *   2. finds MinGW-w64 g++ (the one picked, kit\\mingw64, or downloaded and checked against its SHA-256)
 *   3. maps the program (ps2_analyzer, once: the result is the game's profile) and turns it into C++ (ps2_recomp)
 *   4. compiles the C++ and the profile's own files, keeping what did not change
 *   5. links with the prebuilt runtime and writes the game folder
 * A profile is a folder profiles\\<serial> beside the setup; edit it and run again. Each step has its log in
 * <game folder>\\logs, with a report of where it stopped. See build_setup.sh.
 * --auto runs without questions with the fields of the .ini file and exits (0: built). */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#define COBJMACROS
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <bcrypt.h>
#include <stdarg.h>

#ifndef KIT_VERSION
#define KIT_VERSION L"0.1"
#endif
#define WM_APP_OUT (WM_APP + 1)
#define WM_APP_DONE (WM_APP + 2)
#define WM_APP_STEP (WM_APP + 3)
#define STEPS 5
#define MINGW_URL L"https://github.com/brechtsanders/winlibs_mingw/releases/download/14.3.0posix-12.0.0-msvcrt-r1/winlibs-x86_64-posix-seh-gcc-14.3.0-mingw-w64msvcrt-12.0.0-r1.zip"
#define MINGW_SHA256 "fa091f1be38b8de5a3559e461afaa876449e11277dafce7c859c929a5c7e86ef"
enum { F_ROM, F_CC, F_DEST, NF };
enum { ID_EDIT=100, ID_BROWSE=120, ID_START=200, ID_OPEN, ID_LANG, ID_COPY, ID_LOG };
#include "languages.h"
#define GAME L"PS2Recomp Plus"
#define ACCENT RGB(36,108,92)
#define BRIGHT RGB(120,214,186)
static HINSTANCE hinst;
static HWND hwnd,h_label[NF],h_edit[NF],h_browse[NF],h_log,h_status,h_start,h_open;
static HFONT f_ui,f_title,f_small,f_mono,f_title2,f_title3,f_small2;
static UINT dpi = 96;
static HANDLE job;
static volatile LONG running, cancel;
static int finished_ok;
static wchar_t here[MAX_PATH], ini[MAX_PATH];
static wchar_t a_rom[MAX_PATH], a_cc[MAX_PATH], a_dest[MAX_PATH];

static int a_auto, stage_now;
static void fail(const wchar_t *fmt, ...);
static int downloaded_compiler(void);
static int bundled_compiler(void);
#include "common.h"
#include "design.h"
#include "logview.h"

#define LONGP (MAX_PATH * 2)
static void join(wchar_t *out, const wchar_t *a, const wchar_t *b) { swprintf(out, LONGP, L"%ls\\%ls", a, b); }
static void mkdirs(const wchar_t *dir) { SHCreateDirectoryExW(NULL, dir, NULL); }
static int step(int n) { stage_now = n; PostMessageW(hwnd, WM_APP_STEP, n, 0); post(L"%ls\n", T->steps[n]); return !cancel; }
static int bundled_compiler(void) { wchar_t p[MAX_PATH]; full(L"kit\\mingw64\\bin\\g++.exe", p); return exists(p); }

/* ---- child processes: everything runs inside the job, so closing the window stops it */
static HANDLE spawn(wchar_t *cmd, const wchar_t *cwd, const wchar_t *logfile) {
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE out = CreateFileW(logfile, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (out == INVALID_HANDLE_VALUE) { fail(L" cannot write %ls (error %lu)", logfile, GetLastError()); return NULL; }
	HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ, &sa, OPEN_EXISTING, 0, NULL);
	STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdOutput = out, .hStdError = out, .hStdInput = nul };
	PROCESS_INFORMATION pi;
	BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, NULL, cwd, &si, &pi);
	DWORD err = GetLastError();
	CloseHandle(out); CloseHandle(nul);
	if (!ok) { fail(L" could not start %ls (error %lu)", cmd, err); return NULL; }
	AssignProcessToJobObject(job, pi.hProcess); ResumeThread(pi.hThread); CloseHandle(pi.hThread);
	return pi.hProcess;
}
/* the end of a tool's log (the errors are there), into the window's log */
static void show_tail(const wchar_t *logfile) {
	HANDLE f = CreateFileW(logfile, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return;
	static char buf[6001]; LARGE_INTEGER size; GetFileSizeEx(f, &size);
	LARGE_INTEGER at; at.QuadPart = size.QuadPart > 6000 ? size.QuadPart - 6000 : 0;
	SetFilePointerEx(f, at, NULL, FILE_BEGIN);
	DWORD n = 0; ReadFile(f, buf, 6000, &n, NULL); CloseHandle(f); buf[n] = 0;
	static wchar_t w[6001]; int wn = MultiByteToWideChar(CP_UTF8, 0, buf, n, w, 6000); w[wn > 0 ? wn : 0] = 0;
	for (wchar_t *line = w; *line;) {
		wchar_t *end = wcschr(line, L'\n'); if (end) *end = 0;
		wchar_t text[1900]; swprintf(text, 1900, L"%.1800ls", line); post(L"  %ls\n", text);
		if (!end) break; line = end + 1;
	}
}
static int run(wchar_t *cmd, const wchar_t *cwd, const wchar_t *logfile, int show) {
	HANDLE p = spawn(cmd, cwd, logfile); if (!p) return 0;
	WaitForSingleObject(p, INFINITE);
	DWORD code = 1; GetExitCodeProcess(p, &code); CloseHandle(p);
	if (cancel) return 0;
	if (show || code) show_tail(logfile);
	if (code) fail(L"A tool ended with code %lu. Log: %ls", code, logfile);
	return code == 0;
}

/* ---- files */
static void forward(wchar_t *p) { for (; *p; p++) if (*p == L'\\') *p = L'/'; }
static int write_utf8(const wchar_t *path, const wchar_t *text) {
	int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
	char *b = malloc(n); if (!b) return 0;
	WideCharToMultiByte(CP_UTF8, 0, text, -1, b, n, NULL, NULL);
	HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	DWORD w = 0; int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, b, n - 1, &w, NULL) && w == (DWORD)(n - 1);
	if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
	free(b); return ok;
}
typedef struct { wchar_t **v; int n, cap; } List;
static void add(List *l, const wchar_t *s) {
	if (l->n == l->cap) { l->cap = l->cap ? l->cap * 2 : 256; l->v = realloc(l->v, l->cap * sizeof *l->v); }
	l->v[l->n++] = _wcsdup(s);
}
static void clear(List *l) { for (int i = 0; i < l->n; i++) free(l->v[i]); free(l->v); memset(l, 0, sizeof *l); }
static int by_name(const void *a, const void *b) { return wcscmp(*(wchar_t *const *)a, *(wchar_t *const *)b); }
static void list_files(const wchar_t *dir, const wchar_t *pattern, List *l) {
	wchar_t p[LONGP]; join(p, dir, pattern);
	WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(p, &fd);
	if (h == INVALID_HANDLE_VALUE) return;
	do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) add(l, fd.cFileName); } while (FindNextFileW(h, &fd));
	FindClose(h);
	qsort(l->v, l->n, sizeof *l->v, by_name);
}
static int copy_matching(const wchar_t *from, const wchar_t *pattern, const wchar_t *to) {
	List l = { 0 }; list_files(from, pattern, &l); int ok = 1;
	for (int i = 0; ok && i < l.n; i++) {
		wchar_t a[LONGP], b[LONGP]; join(a, from, l.v[i]); join(b, to, l.v[i]);
		if (!CopyFileW(a, b, FALSE)) { fail(L" could not copy %ls (error %lu)", l.v[i], GetLastError()); ok = 0; }
	}
	clear(&l); return ok;
}
static void remove_tree(const wchar_t *dir) {
	wchar_t from[LONGP + 2] = { 0 }; wcsncpy(from, dir, LONGP);
	SHFILEOPSTRUCTW op = { .wFunc = FO_DELETE, .pFrom = from, .fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT };
	SHFileOperationW(&op);
}

/* ---- MinGW */
static int sha256_matches(const wchar_t *path, const char *want) {
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	BCRYPT_ALG_HANDLE alg = 0; BCRYPT_HASH_HANDLE hash = 0; unsigned char digest[32]; int ok = 0;
	static unsigned char buf[65536]; DWORD n;
	if (!BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) && !BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0)) {
		while (ReadFile(f, buf, sizeof buf, &n, NULL) && n) BCryptHashData(hash, buf, n, 0);
		if (!BCryptFinishHash(hash, digest, 32, 0)) {
			char hex[65]; for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", digest[i]);
			ok = !strcmp(hex, want);
		}
	}
	if (hash) BCryptDestroyHash(hash); if (alg) BCryptCloseAlgorithmProvider(alg, 0); CloseHandle(f);
	return ok;
}
static int get_compiler(const wchar_t *build, wchar_t *gxx) {
	if (*a_cc) {
		const wchar_t *name = wcsrchr(a_cc, L'\\'); name = name ? name + 1 : a_cc;
		if (_wcsicmp(name, L"g++.exe") || !exists(a_cc)) { fail(L" %ls is not a MinGW-w64 g++.exe", a_cc); return 0; }
		wcscpy(gxx, a_cc); return 1;
	}
	full(L"kit\\mingw64\\bin\\g++.exe", gxx);
	if (exists(gxx)) return 1;
	wchar_t dir[LONGP], zip[LONGP], log[LONGP], sys[MAX_PATH], cmd[4 * LONGP], done[LONGP];
	join(dir, build, L"mingw"); join(zip, build, L"mingw.zip"); join(log, build, L"download.log"); join(done, dir, L"complete");
	swprintf(gxx, LONGP, L"%ls\\mingw64\\bin\\g++.exe", dir);
	if (exists(done) && exists(gxx)) return 1; /* the marker is only written after a whole unpack */
	GetSystemDirectoryW(sys, MAX_PATH);
	if (!sha256_matches(zip, MINGW_SHA256)) {
		post(L"  MinGW-w64 GCC 14.3.0 (github.com/brechtsanders/winlibs_mingw)...\n");
		swprintf(cmd, 4 * LONGP, L"\"%ls\\curl.exe\" -fL --retry 3 -sS -o \"%ls\" %ls", sys, zip, MINGW_URL);
		if (!run(cmd, build, log, 0)) return 0;
		if (!sha256_matches(zip, MINGW_SHA256)) { fail(L" the downloaded compiler does not match its SHA-256"); return 0; }
	}
	post(L"  unpacking the compiler (about 1 GB)...\n");
	remove_tree(dir); mkdirs(dir);
	swprintf(cmd, 4 * LONGP, L"\"%ls\\tar.exe\" -xf \"%ls\" -C \"%ls\"", sys, zip, dir);
	if (!run(cmd, build, log, 0)) return 0;
	if (!exists(gxx)) { fail(L" g++.exe not found after unpacking"); return 0; }
	DeleteFileW(zip);
	return write_utf8(done, L"ok");
}

/* g++ finds its DLLs through PATH; variables of another installed compiler must not leak in */
static void compiler_environment(const wchar_t *gxx) {
	static wchar_t path[32768], old[32000]; wchar_t bin[LONGP]; wcscpy(bin, gxx);
	wchar_t *slash = wcsrchr(bin, L'\\'); if (slash) *slash = 0;
	DWORD n = GetEnvironmentVariableW(L"PATH", old, 32000); if (!n || n >= 32000) *old = 0;
	swprintf(path, 32768, L"%ls;%ls", bin, old); SetEnvironmentVariableW(L"PATH", path);
	const wchar_t *drop[] = { L"CPATH", L"C_INCLUDE_PATH", L"CPLUS_INCLUDE_PATH", L"LIBRARY_PATH", L"GCC_EXEC_PREFIX", L"COMPILER_PATH" };
	for (int i = 0; i < 6; i++) SetEnvironmentVariableW(drop[i], NULL);
}

/* ---- the report: what failed and where to fix it */
static wchar_t game_exe[64] = L"game.exe";
static wchar_t profile[LONGP], logs[LONGP];
static char elf_name[64], serial[64];
static wchar_t report[1 << 16];
static size_t report_len;

static void note(const wchar_t *fmt, ...) {
	wchar_t line[1200]; va_list ap; va_start(ap, fmt); vswprintf(line, 1200, fmt, ap); va_end(ap);
	size_t n = wcslen(line);
	if (report_len + n + 2 < (1 << 16)) { wcscpy(report + report_len, line); report_len += n; report[report_len++] = L'\n'; report[report_len] = 0; }
}
static void fail(const wchar_t *fmt, ...) {
	wchar_t line[1200]; va_list ap; va_start(ap, fmt); vswprintf(line, 1200, fmt, ap); va_end(ap);
	post(L"ERROR: %ls\n", line);
	note(L"- %ls", line);
}
static void tee(const wchar_t *line) {
	if (a_auto) { wprintf(L"%ls", line); fflush(stdout); }
	if (!*logs) return;
	wchar_t p[MAX_PATH * 2]; swprintf(p, MAX_PATH * 2, L"%ls\\setup.log", logs);
	FILE *f = _wfopen(p, L"ab"); if (!f) return;
	char b[6000]; int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, b, sizeof b, NULL, NULL);
	if (n > 1) fwrite(b, 1, n - 1, f);
	fclose(f);
}
static char *read_all(const wchar_t *path, size_t *size) {
	FILE *f = _wfopen(path, L"rb"); if (!f) return NULL;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	char *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
	fclose(f);
	if (b) { b[n] = 0; if (size) *size = (size_t)n; }
	return b;
}
static int write_all(const wchar_t *path, const void *data, size_t n) {
	FILE *f = _wfopen(path, L"wb"); if (!f) return 0;
	int ok = fwrite(data, 1, n, f) == n;
	return fclose(f) == 0 && ok;
}
static unsigned long long fnv(unsigned long long h, const void *data, size_t n) {
	const unsigned char *p = data; while (n--) h = (h ^ *p++) * 1099511628211ull;
	return h;
}
#define FNV_START 1469598103934665603ull
static unsigned long long fnv_file(unsigned long long h, const wchar_t *path) {
	size_t n = 0; char *b = read_all(path, &n); if (!b) return fnv(h, "-", 1);
	h = fnv(h, b, n); free(b); return h;
}
static int same_stamp(const wchar_t *path, unsigned long long h) {
	size_t n; char *b = read_all(path, &n); if (!b) return 0;
	char want[24]; sprintf(want, "%016llx", h);
	int same = !strcmp(b, want); free(b); return same;
}
/* one key = "value" line, the value in UTF-8 with TOML escapes */
static void put_string(FILE *f, const char *key, const wchar_t *value) {
	static char text[3 * LONGP];
	if (!WideCharToMultiByte(CP_UTF8, 0, value, -1, text, sizeof text, NULL, NULL)) return;
	fprintf(f, "%s = \"", key);
	for (const char *c = text; *c; c++) { if (*c == '\\' || *c == '"') fputc('\\', f); fputc(*c, f); }
	fputs("\"\r\n", f);
}
/* replaces boot_elf and disc_image in the settings and keeps every other line as it was */
static int set_boot(const wchar_t *path, const wchar_t *elf, const wchar_t *disc) {
	size_t size = 0; char *old = read_all(path, &size);
	FILE *f = _wfopen(path, L"wb"); if (!f) { free(old); return 0; }
	for (size_t at = 0; old && at < size;) {
		size_t end = at; while (end < size && old[end] != '\n') end++;
		if (end < size) end++;
		size_t key = at; while (key < end && (old[key] == ' ' || old[key] == '\t')) key++;
		if (!(end - key > 8 && !strncmp(old + key, "boot_elf", 8)) && !(end - key > 10 && !strncmp(old + key, "disc_image", 10))) {
			fwrite(old + at, 1, end - at, f);
			if (old[end - 1] != '\n') fputs("\r\n", f);
		}
		at = end;
	}
	put_string(f, "boot_elf", elf); put_string(f, "disc_image", disc);
	int ok = !ferror(f); free(old);
	return fclose(f) == 0 && ok;
}
static void write_stamp(const wchar_t *path, unsigned long long h) { char t[24]; sprintf(t, "%016llx", h); write_all(path, t, 16); }

/* ---- the disc image (ISO 9660) */
static int sector(FILE *f, unsigned lba, unsigned char *out) {
	return !_fseeki64(f, (long long)lba * 2048, SEEK_SET) && fread(out, 1, 2048, f) == 2048;
}
static unsigned le32(const unsigned char *p) { return p[0] | p[1] << 8 | p[2] << 16 | (unsigned)p[3] << 24; }
/* looks for one name in a directory; with name NULL, notes the files that may hold more code */
static int in_directory(FILE *f, unsigned lba, unsigned size, const char *name, unsigned *out_lba, unsigned *out_size) {
	unsigned char s[2048];
	for (unsigned k = 0; k * 2048u < size && k < 4096; k++) {
		if (!sector(f, lba + k, s)) return 0;
		for (unsigned at = 0; at + 34 <= 2048 && s[at] && at + s[at] <= 2048; at += s[at]) {
			unsigned len = s[at + 32]; char entry[256];
			if (33 + len > s[at]) break;
			memcpy(entry, s + at + 33, len); entry[len] = 0;
			char *semi = strchr(entry, ';'); if (semi) *semi = 0;
			size_t n = strlen(entry); if (n && entry[n - 1] == '.') entry[n - 1] = 0;
			if (name) {
				if (!_stricmp(entry, name)) { *out_lba = le32(s + at + 2); *out_size = le32(s + at + 10); return 1; }
			} else {
				const char *dot = strrchr(entry, '.');
				if (dot && (!_stricmp(dot, ".ELF") || !_stricmp(dot, ".OVL") || !_stricmp(dot, ".REL"))) note(L"  - %hs", entry);
			}
		}
	}
	return 0;
}
static int find_file(FILE *f, unsigned root, unsigned root_size, const char *path, unsigned *lba, unsigned *size) {
	char part[256]; unsigned d = root, n = root_size;
	while (*path == '\\' || *path == '/') path++;
	for (;;) {
		size_t len = strcspn(path, "\\/"); if (!len || len > 255) return 0;
		memcpy(part, path, len); part[len] = 0;
		if (!in_directory(f, d, n, part, lba, size)) return 0;
		path += len; while (*path == '\\' || *path == '/') path++;
		if (!*path) return 1;
		d = *lba; n = *size;
	}
}
static int read_disc(const wchar_t *work) {
	FILE *f = _wfopen(a_rom, L"rb"); if (!f) { fail(L"The disc image cannot be opened."); return 0; }
	unsigned char s[2048]; unsigned lba, size, root, root_size;
	int ok = 0;
	if (!sector(f, 16, s) || memcmp(s + 1, "CD001", 5)) { fail(L"Not an ISO 9660 image (only .iso is read; convert .bin or .chd first)."); goto out; }
	root = le32(s + 158); root_size = le32(s + 166);
	if (!find_file(f, root, root_size, "SYSTEM.CNF", &lba, &size) || size > 2047 || !sector(f, lba, s)) { fail(L"SYSTEM.CNF not found: not a PS2 game disc."); goto out; }
	s[size] = 0;
	char *boot = strstr((char *)s, "BOOT2"), *path = boot ? strstr(boot, "cdrom0:") : NULL;
	if (!path) { fail(L"SYSTEM.CNF has no BOOT2 line."); goto out; }
	path += 7; path[strcspn(path, ";\r\n \t")] = 0;
	while (*path == '\\' || *path == '/') path++;
	const char *name = path; for (const char *c = path; *c; c++) if (*c == '\\' || *c == '/') name = c + 1;
	if (!*name || strlen(name) >= sizeof elf_name) { fail(L"Unexpected boot path in SYSTEM.CNF."); goto out; }
	strcpy(elf_name, name);
	/* SLUS_000.00 is the disc SLUS-00000 */
	int k = 0;
	for (const char *c = name; *c && k < 63; c++) if (*c != '.') serial[k++] = *c == '_' ? '-' : (strchr("\\/:*?\"<>| %", *c) ? '-' : *c);
	serial[k] = 0;
	if (!find_file(f, root, root_size, path, &lba, &size) || size < 64 || size > (64u << 20)) { fail(L"The boot program %hs was not found on the disc.", path); goto out; }
	unsigned char *elf = malloc((size_t)size + 2048);
	if (!elf) goto out;
	for (unsigned i = 0; i * 2048u < size; i++) if (!sector(f, lba + i, elf + i * 2048u)) { fail(L"The disc image is cut short."); free(elf); goto out; }
	if (memcmp(elf, "\x7f""ELF", 4)) { fail(L"%hs is not an ELF program.", elf_name); free(elf); goto out; }
	wchar_t p[LONGP]; join(p, work, L"game.elf");
	ok = write_all(p, elf, size); free(elf);
	if (!ok) { fail(L"Could not write the game's program to the build folder."); goto out; }
	post(L"  %hs  (%hs, %u KB)\n", serial, elf_name, size / 1024);
	note(L"Game: %hs (boot program %hs, %u KB)", serial, elf_name, size / 1024);
	note(L"Other program files in the disc's root folder (their code is NOT recompiled unless the profile handles it):");
	in_directory(f, root, root_size, NULL, NULL, NULL);
out:
	fclose(f);
	return ok;
}

/* ---- map and recompile */
/* the profile's config with the paths of this build */
static int place_config(const wchar_t *from, const wchar_t *to, int has_csv) {
	size_t n = 0; char *text = read_all(from, &n); if (!text) return 0;
	FILE *f = _wfopen(to, L"wb"); if (!f) { free(text); return 0; }
	for (char *p = text; *p;) {
		char *end = strchr(p, '\n'); size_t len = end ? (size_t)(end - p + 1) : strlen(p);
		char *k = p; while (*k == ' ' || *k == '\t') k++;
		const char *keys[] = { "input", "output", "ghidra_output" };
		int which = -1;
		for (int i = 0; i < 3; i++) { size_t l = strlen(keys[i]); if (!strncmp(k, keys[i], l) && (k[l] == ' ' || k[l] == '=')) which = i; }
		if (which == 0) fputs("input = \"game.elf\"\n", f);
		else if (which == 1) fputs("output = \"./output/\"\n", f);
		else if (which == 2) fprintf(f, "ghidra_output = \"%s\"\n", has_csv ? "functions.csv" : "");
		else fwrite(p, 1, len, f);
		p += len;
	}
	free(text);
	return fclose(f) == 0;
}
static void first_notes(const wchar_t *path) {
	if (exists(path)) return;
	char text[1024];
	int n = sprintf(text,
		"# %s\r\n\r\nProfile of this game. Edit and run the setup again.\r\n\r\n"
		"- config.toml: what ps2_analyzer found. Add stubs (name@address) and instruction patches here.\r\n"
		"- functions.csv: optional function map exported from Ghidra; used when present.\r\n"
		"- *.cpp: this game's own overrides (PS2_REGISTER_GAME_OVERRIDE), compiled into the game.\r\n\r\n"
		"Put no code or data from the game in this folder.\r\n\r\n## Status\r\n\r\n- \r\n", serial);
	write_all(path, text, n);
}
/* counts the recompiler's complaints and lists the first ones */
static void summarize_recompile(const wchar_t *logfile) {
	char *text = read_all(logfile, NULL); if (!text) return;
	int count = 0;
	for (char *p = strstr(text, "[error]"); p; p = strstr(p + 7, "[error]")) count++;
	if (count) {
		note(L"The recompiler could not translate %d instruction(s). Often data read as code; a Ghidra map helps. First ones:", count);
		int shown = 0;
		for (char *p = strstr(text, "[error]"); p && shown < 5; p = strstr(p + 7, "[error]"), shown++) {
			char line[300]; size_t len = strcspn(p, "\r\n"); if (len > 299) len = 299;
			memcpy(line, p, len); line[len] = 0; note(L"  %hs", line);
		}
		post(L"  %d instruction(s) not translated (see the report)\n", count);
	}
	free(text);
}
static int generate(const wchar_t *build, const wchar_t *kit, const wchar_t *work) {
	wchar_t analyzer[LONGP], recomp[LONGP], log[LONGP], cfg[LONGP], own[LONGP], csv[LONGP], notes[LONGP], p[LONGP], stamp[LONGP], cmd[4 * LONGP];
	swprintf(analyzer, LONGP, L"%ls\\tools\\ps2_analyzer.exe", kit);
	swprintf(recomp, LONGP, L"%ls\\tools\\ps2_recomp.exe", kit);
	join(own, profile, L"config.toml"); join(csv, profile, L"functions.csv"); join(notes, profile, L"NOTES.md");
	mkdirs(profile);
	first_notes(notes);
	if (!exists(own)) {
		post(L"  new profile: mapping the program (ps2_analyzer)...\n");
		join(log, logs, L"2-analyze.log");
		swprintf(cmd, 4 * LONGP, L"\"%ls\" game.elf config.toml", analyzer);
		if (!run(cmd, work, log, 0)) return 0;
		join(p, work, L"config.toml");
		if (!CopyFileW(p, own, FALSE)) { fail(L"Could not write the profile %ls", own); return 0; }
	}
	post(L"  profile: %ls\n", profile);
	note(L"Profile: %ls", profile);
	int has_csv = exists(csv);
	join(cfg, work, L"config.toml"); join(p, work, L"functions.csv");
	if (has_csv && !CopyFileW(csv, p, FALSE)) { fail(L"Could not copy functions.csv"); return 0; }
	if (!place_config(own, cfg, has_csv)) { fail(L"Could not read %ls", own); return 0; }
	if (!has_csv) note(L"No functions.csv: function boundaries are the analyzer's own guess. A Ghidra export is more reliable.");

	unsigned long long h = fnv_file(FNV_START, cfg);
	join(p, work, L"game.elf"); h = fnv_file(h, p);
	h = fnv_file(h, csv); h = fnv_file(h, recomp);
	join(stamp, build, L"generate.stamp");
	join(p, work, L"output\\register_functions.cpp");
	if (same_stamp(stamp, h) && exists(p)) { post(L"  C++: unchanged, kept from the last run\n"); return 1; }
	DeleteFileW(stamp);
	join(p, work, L"output"); remove_tree(p); mkdirs(p);
	post(L"  C++ (ps2_recomp)...\n");
	join(log, logs, L"3-recompile.log");
	swprintf(cmd, 4 * LONGP, L"\"%ls\" config.toml", recomp);
	if (!run(cmd, work, log, 0)) return 0;
	join(p, work, L"output\\register_functions.cpp");
	if (!exists(p)) { fail(L"ps2_recomp wrote no register_functions.cpp. Log: %ls", log); return 0; }
	summarize_recompile(log);
	write_stamp(stamp, h);
	return 1;
}

/* ---- compile */
static int compile_jobs(void) {
	SYSTEM_INFO si; GetSystemInfo(&si);
	MEMORYSTATUSEX m = { sizeof m }; GlobalMemoryStatusEx(&m);
	int by_cpu = (int)si.dwNumberOfProcessors, by_mem = (int)(m.ullTotalPhys / (1536ull << 20));
	int n = by_cpu < by_mem ? by_cpu : by_mem;
	return n < 1 ? 1 : n > 32 ? 32 : n;
}
typedef struct { wchar_t source[LONGP], object[LONGP]; unsigned long long hash; int function_table; } Unit;
static Unit *units; static int unit_count, unit_cap;
static unsigned long long flags_hash;

static int add_unit(const wchar_t *build, const wchar_t *source, const wchar_t *name, unsigned long long hash) {
	if (unit_count == unit_cap) { unit_cap = unit_cap ? unit_cap * 2 : 512; units = realloc(units, unit_cap * sizeof *units); if (!units) return 0; }
	Unit *u = &units[unit_count++];
	wcscpy(u->source, source); swprintf(u->object, LONGP, L"%ls\\obj\\%ls.obj", build, name); u->hash = hash;
	/* GCC spends minutes optimizing large generated dispatch tables. */
	u->function_table = !wcscmp(name, L"u_register_functions.cpp");
	if (u->function_table) u->hash = fnv(u->hash, "-O0", 3);
	return 1;
}
/* Generated files are grouped by the guest address in their name, so that one new function changes one unit. */
static unsigned bucket_of(const wchar_t *name) {
	const wchar_t *x = NULL; for (const wchar_t *c = name; (c = wcsstr(c, L"_0x")); c += 3) x = c + 3;
	return x ? (unsigned)(wcstoul(x, NULL, 16) >> 13) : 0xFFFFFFFFu;
}
typedef struct { unsigned bucket; int index; } Placed;
static int by_bucket(const void *a, const void *b) {
	const Placed *x = a, *y = b;
	return x->bucket != y->bucket ? (x->bucket < y->bucket ? -1 : 1) : x->index - y->index;
}
static int make_units(const wchar_t *build, const wchar_t *work) {
	wchar_t output[LONGP], dir[LONGP], path[LONGP], p[LONGP];
	join(output, work, L"output"); join(dir, build, L"units"); remove_tree(dir); mkdirs(dir);
	join(p, build, L"obj"); mkdirs(p);
	unit_count = 0;
	List gen = { 0 }; list_files(output, L"*.cpp", &gen);
	if (!gen.n) { fail(L"No generated C++ files."); return 0; }
	Placed *placed = malloc(gen.n * sizeof *placed); if (!placed) return 0;
	for (int i = 0; i < gen.n; i++) { placed[i].bucket = bucket_of(gen.v[i]); placed[i].index = i; }
	qsort(placed, gen.n, sizeof *placed, by_bucket);
	static wchar_t text[1 << 20];
	int ok = 1;
	for (int i = 0; ok && i < gen.n;) {
		size_t len = 0; unsigned long long h = flags_hash; int k = i;
		/* files with no address (the function table) are units of their own */
		for (; k < gen.n && placed[k].bucket == placed[i].bucket && len < (1 << 20) - LONGP - 32; k++) {
			join(p, output, gen.v[placed[k].index]);
			h = fnv_file(fnv(h, gen.v[placed[k].index], wcslen(gen.v[placed[k].index]) * sizeof(wchar_t)), p);
			forward(p);
			len += swprintf(text + len, LONGP + 16, L"#include \"%ls\"\n", p);
			if (placed[i].bucket == 0xFFFFFFFFu) { k++; break; }
		}
		wchar_t name[128];
		if (placed[i].bucket == 0xFFFFFFFFu) swprintf(name, 128, L"u_%.100ls", gen.v[placed[i].index]);
		else swprintf(name, 128, L"u_%05x", placed[i].bucket);
		swprintf(path, LONGP, L"%ls\\%ls.cpp", dir, name);
		ok = write_utf8(path, text) && add_unit(build, path, name, h);
		i = k;
	}
	free(placed); clear(&gen);
	/* the profile's own code */
	List own = { 0 }; list_files(profile, L"*.cpp", &own);
	for (int i = 0; ok && i < own.n; i++) {
		wchar_t name[128]; swprintf(name, 128, L"p_%.100ls", own.v[i]);
		join(p, profile, own.v[i]);
		ok = add_unit(build, p, name, fnv_file(flags_hash, p));
	}
	clear(&own);
	return ok;
}
static int write_flags(const wchar_t *build, const wchar_t *kit, const wchar_t *work) {
	static wchar_t text[16 * LONGP];
	wchar_t k[LONGP], w[LONGP]; wcscpy(k, kit); wcscpy(w, work); forward(k); forward(w);
	int n = swprintf(text, 16 * LONGP, L"-O2 -w -std=gnu++20 -msse4.1 -Wa,-mbig-obj -DNDEBUG -DPLATFORM_DESKTOP -DGRAPHICS_API_OPENGL_33 "
		L"-DPS2X_ENABLE_IOP_RPC_TRACE=1 -DPS2_RUNTIME_LOGS=1\n\"-I%ls/output\"\n", w);
	const wchar_t *dirs[] = { L"runtime", L"kernel", L"raylib", L"glfw", L"iop" };
	for (int i = 0; i < 5; i++) n += swprintf(text + n, LONGP, L"\"-I%ls/include/%ls\"\n", k, dirs[i]);
	wchar_t path[LONGP]; join(path, build, L"flags.rsp");
	/* a new kit (other runtime headers) rebuilds everything */
	wchar_t lib[LONGP]; join(lib, kit, L"lib.zip");
	flags_hash = fnv_file(fnv(FNV_START, text, n * sizeof *text), lib);
	return write_utf8(path, text);
}
static int compile(const wchar_t *build, const wchar_t *gxx) {
	int jobs = compile_jobs(), next = 0, done = 0, live = 0, bad = 0, kept = 0, reused = 0;
	static HANDLE proc[32]; static int which[32];
	wchar_t errors[LONGP]; join(errors, logs, L"4-compile.log"); DeleteFileW(errors);
	FILE *all = NULL;
	int *todo = malloc((unit_count + 1) * sizeof *todo), count = 0; if (!todo) return 0;
	for (int i = 0; i < unit_count; i++) {
		wchar_t stamp[LONGP]; swprintf(stamp, LONGP, L"%ls.hash", units[i].object);
		if (exists(units[i].object) && same_stamp(stamp, units[i].hash)) reused++;
		else { DeleteFileW(stamp); todo[count++] = i; }
	}
	post(L"  %d units (%d kept), %d in parallel\n", unit_count, reused, jobs);
	ULONGLONG start = GetTickCount64(), last_progress = start;
	while (done < count && !cancel) {
		/* a few failures are collected before stopping, to fix more than one per run */
		while (live < jobs && next < count && bad < 10) {
			Unit *u = &units[todo[next]];
			wchar_t log[LONGP], cmd[4 * LONGP]; swprintf(log, LONGP, L"%ls.log", u->object);
			swprintf(cmd, 4 * LONGP, L"\"%ls\" @flags.rsp%ls -c \"%ls\" -o \"%ls\"", gxx, u->function_table ? L" -O0" : L"", u->source, u->object);
			HANDLE p = spawn(cmd, build, log);
			if (!p) { bad = 10; break; }
			proc[live] = p; which[live] = todo[next++]; live++;
		}
		if (!live) break;
		DWORD r = WaitForMultipleObjects(live, proc, FALSE, 500);
		if (r == WAIT_TIMEOUT) {
			ULONGLONG now = GetTickCount64();
			if (now - last_progress >= 1000) {
				ULONGLONG spent = (now - start) / 1000;
				wchar_t line[200];
				swprintf(line, 200, L"  %d/%d (%d%%)   %llu:%02llu", done, count, done * 100 / count, spent / 60, spent % 60);
				if (kept) post_over(line); else { post(L"%ls\n", line); kept = 1; }
				last_progress = now;
			}
			continue;
		}
		if (r >= WAIT_OBJECT_0 + live) { bad = 10; break; }
		int i = r - WAIT_OBJECT_0; DWORD code = 1; GetExitCodeProcess(proc[i], &code); CloseHandle(proc[i]);
		int s = which[i]; proc[i] = proc[live - 1]; which[i] = which[live - 1]; live--; done++;
		wchar_t log[LONGP], stamp[LONGP];
		swprintf(log, LONGP, L"%ls.log", units[s].object); swprintf(stamp, LONGP, L"%ls.hash", units[s].object);
		if (cancel) break;
		if (!code) write_stamp(stamp, units[s].hash);
		else {
			bad++; kept = 0;
			fail(L"%ls did not compile.", units[s].source); show_tail(log);
			char *t = read_all(log, NULL);
			if (!all) all = _wfopen(errors, L"wb");
			if (t && all) fprintf(all, "==== %ls\r\n%s\r\n", units[s].source, t);
			char *e = t ? strstr(t, "error") : NULL;
			if (e) { while (e > t && e[-1] != '\n') e--; e[strcspn(e, "\r\n")] = 0; note(L"  %.900hs", e); }
			free(t);
		}
		wchar_t line[200];
		last_progress = GetTickCount64();
		ULONGLONG spent = (last_progress - start) / 1000, left = spent * (count - done) / done;
		swprintf(line, 200, L"  %d/%d (%d%%)   %llu:%02llu  (~%llu min)", done, count, done * 100 / count, spent / 60, spent % 60, (left + 59) / 60);
		if (kept) post_over(line); else { post(L"%ls\n", line); kept = 1; }
		if (a_auto && done % 10 == 0) wprintf(L"%ls\n", line);
	}
	for (int i = 0; i < live; i++) { TerminateProcess(proc[i], 1); CloseHandle(proc[i]); }
	if (all) fclose(all);
	free(todo);
	if (bad) note(L"All compiler messages: %ls", errors);
	return !bad && !cancel && done == count;
}

/* ---- link and install */
static void summarize_link(const wchar_t *logfile) {
	char *t = read_all(logfile, NULL); if (!t) return;
	int shown = 0; char seen[40][200];
	for (char *p = strstr(t, "undefined reference to"); p && shown < 40; p = strstr(p + 10, "undefined reference to")) {
		char line[200]; size_t len = strcspn(p, "\r\n"); if (len > 199) len = 199;
		memcpy(line, p, len); line[len] = 0;
		int again = 0; for (int i = 0; i < shown; i++) if (!strcmp(seen[i], line)) again = 1;
		if (!again) { strcpy(seen[shown++], line); note(L"  %hs", line); }
	}
	free(t);
}
static int link_game(const wchar_t *build, const wchar_t *gxx) {
	size_t cap = (size_t)(unit_count + 80) * (LONGP + 4), n = 0;
	wchar_t *text = malloc(cap * sizeof *text); if (!text) return 0;
#define PUT(p) do { wchar_t q[LONGP]; wcsncpy(q, p, LONGP - 1); q[LONGP - 1] = 0; forward(q); n += swprintf(text + n, cap - n, L"\"%ls\"\n", q); } while (0)
	for (int i = 0; i < unit_count; i++) PUT(units[i].object);
	wchar_t lib[LONGP], order[LONGP]; join(lib, build, L"lib"); join(order, lib, L"order.txt");
	/* order.txt: one library (or object) of the runtime per line, in link order */
	FILE *f = _wfopen(order, L"r"); if (!f) { fail(L"%ls is missing", order); free(text); return 0; }
	wchar_t line[256];
	while (fgetws(line, 256, f)) {
		line[wcscspn(line, L"\r\n")] = 0; if (!*line) continue;
		if (*line == L'-') n += swprintf(text + n, cap - n, L"%ls\n", line);
		else { wchar_t p[LONGP]; join(p, lib, line); PUT(p); }
	}
	fclose(f);
#undef PUT
	wchar_t rsp[LONGP], log[LONGP], exe[LONGP], cmd[4 * LONGP];
	join(rsp, build, L"link.rsp"); join(log, logs, L"5-link.log"); join(exe, build, L"game.exe");
	DeleteFileW(exe);
	int ok = write_utf8(rsp, text); free(text);
	if (!ok) return 0;
	swprintf(cmd, 4 * LONGP, L"\"%ls\" -static -s -mwindows @link.rsp -o game.exe", gxx);
	ok = run(cmd, build, log, 0) && exists(exe);
	if (!ok) summarize_link(log);
	return ok;
}
static int install(const wchar_t *build, const wchar_t *kit, const wchar_t *work) {
	wchar_t a[LONGP], b[LONGP], name[96];
	swprintf(game_exe, 64, L"%hs.exe", serial);
	join(a, build, L"game.exe"); join(b, a_dest, game_exe);
	if (!CopyFileW(a, b, FALSE)) { fail(L"Could not write %ls (error %lu; is the game open?)", game_exe, GetLastError()); return 0; }
	swprintf(name, 96, L"%hs", elf_name);
	join(a, work, L"game.elf"); join(b, a_dest, name);
	if (!CopyFileW(a, b, FALSE)) { fail(L"Could not write %ls (error %lu)", name, GetLastError()); return 0; }
	join(b, a_dest, L"settings.toml");
	if (!exists(b)) write_all(b, "renderer = \"vulkan\"\n", 20);
	/* the runner reads the program and the disc from there when started by a double click, and logs to logs/log.txt */
	if (!set_boot(b, name, a_rom)) { fail(L"Could not write settings.toml"); return 0; }
	join(a, kit, L"licenses"); join(b, a_dest, L"licenses"); mkdirs(b); if (exists(a)) copy_matching(a, L"*", b);
	return 1;
}

/* what the last run of the game complained about */
static void summarize_run(void) {
	wchar_t p[LONGP]; join(p, a_dest, L"logs\\log.txt");
	char *t = read_all(p, NULL); if (!t) return;
	const char *marks[] = { "missing-target", "Unimplemented PS2", "[Syscall TODO]", "[function-table]", "[IOP/RPC trace:unhandled]", "fatal", "exception", "Failed to " };
	static char seen[30][220]; int shown = 0;
	for (char *line = t; *line && shown < 30;) {
		size_t len = strcspn(line, "\r\n"); char keep = line[len]; line[len] = 0;
		for (int m = 0; m < 8; m++) if (strstr(line, marks[m])) {
			char s[220]; snprintf(s, sizeof s, "%s", line);
			int again = 0; for (int i = 0; i < shown; i++) if (!strncmp(seen[i], s, 60)) again = 1;
			if (!again) strcpy(seen[shown++], s);
			break;
		}
		line[len] = keep; line += len; while (*line == '\r' || *line == '\n') line++;
	}
	free(t);
	if (!shown) return;
	note(L"");
	note(L"## From the last run of the game (logs\\log.txt)");
	for (int i = 0; i < shown; i++) note(L"    %hs", seen[i]);
	post(L"  the last run left %d kind(s) of warnings: see the report\n", shown);
}
static void write_report(int ok, int stage_reached) {
	if (!*logs) return;
	const wchar_t *stages[] = { L"reading the disc", L"preparing the compiler", L"mapping and generating C++", L"compiling", L"linking and installing" };
	const wchar_t *hints[] = {
		L"Use a plain .iso of a PS2 game.",
		L"Check the internet connection, or pick a MinGW-w64 g++.exe.",
		L"See 2-analyze.log and 3-recompile.log. Better function boundaries: export functions.csv with Ghidra (ps2xRecomp/tools/ghidra) into the profile.",
		L"See 4-compile.log. A file that fails in generated code usually points to the recompiler (fix in ps2recomp-plus) or to a wrong function boundary (fix in the profile).",
		L"See 5-link.log. An undefined reference is usually a missing stub (runtime) or a function the recompiler did not emit (profile)." };
	static wchar_t all[(1 << 16) + 4096];
	swprintf(all, (1 << 16) + 4096, L"# Setup report\n\nResult: %ls\n%ls%ls%ls%ls%ls\n## Details\n\n%ls",
		ok ? L"the game was built" : L"stopped while ", ok ? L"" : stages[stage_reached], L"\n", ok ? L"Building does not mean running: start the game, then run the setup again to get what it complained about.\n" : L"Where to fix: ",
		ok ? L"" : hints[stage_reached], ok ? L"" : L"\n", report);
	wchar_t p[LONGP]; join(p, logs, L"report.md");
	write_utf8(p, all);
}

static int downloaded_compiler(void) {
	wchar_t p[LONGP]; swprintf(p, LONGP, L"%ls\\_build\\mingw\\complete", a_dest);
	return exists(p);
}

static DWORD WINAPI worker(LPVOID arg) {
	(void)arg;
	int ok = 0;
	static wchar_t kit[LONGP], build[LONGP], work[LONGP], gxx[LONGP], p[LONGP], cmd[4 * LONGP], log[LONGP];
	report_len = 0; report[0] = 0; *logs = 0; stage_now = 0;
	step(0);
	wchar_t k[MAX_PATH]; full(L"kit", k); wcscpy(kit, k);
	const wchar_t *need[] = { L"tools\\ps2_analyzer.exe", L"tools\\ps2_recomp.exe", L"lib.zip", L"include" };
	for (int i = 0; i < 4; i++) { join(p, kit, need[i]); if (!exists(p)) { fail(L"kit\\%ls is missing. Extract the whole ZIP and run the setup from that folder.", need[i]); goto end; } }
	/* the tools take their paths from the command line: keep to what every Windows code page can carry */
	for (const wchar_t *c = a_dest; *c; c++) if (*c > 126) { fail(L"Choose a game folder without accents or special characters."); goto end; }
	for (const wchar_t *c = kit; *c; c++) if (*c > 126) { fail(L"Move the setup to a folder without accents or special characters."); goto end; }
	mkdirs(a_dest);
	join(build, a_dest, L"_build"); mkdirs(build);
	join(work, build, L"work"); mkdirs(work);
	join(logs, a_dest, L"logs"); mkdirs(logs);
	summarize_run();
	{
		ULARGE_INTEGER freeb; if (GetDiskFreeSpaceExW(a_dest, &freeb, NULL, NULL) && freeb.QuadPart < (8ull << 30)) { fail(L"At least 8 GB free are needed in the drive of the game folder."); goto end; }
	}
	if (!read_disc(work)) goto end;
	{
		wchar_t rel[128]; swprintf(rel, 128, L"profiles\\%hs", serial);
		wchar_t dir[MAX_PATH]; full(rel, dir); wcscpy(profile, dir);
	}
	if (!step(1) || !get_compiler(build, gxx)) goto end;
	compiler_environment(gxx);
	{
		wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
		join(p, build, L"lib"); mkdirs(p); join(log, logs, L"unzip.log");
		swprintf(cmd, 4 * LONGP, L"\"%ls\\tar.exe\" -xf \"%ls\\lib.zip\" -C \"%ls\"", sys, kit, p);
		if (!run(cmd, build, log, 0)) goto end;
	}
	if (!step(2) || !generate(build, kit, work)) goto end;
	if (!step(3) || !write_flags(build, kit, work) || !make_units(build, work)) goto end;
	if (!compile(build, gxx)) goto end;
	if (!step(4)) goto end;
	post(L"  link...\n");
	if (!link_game(build, gxx) || !install(build, kit, work)) goto end;
	remove_tree(build); /* a failed run keeps it, to resume */
	post(L"  %ls\\%ls\n", a_dest, game_exe);
	ok = 1;
end:
	write_report(ok, stage_now);
	if (*logs) post(L"  report: %ls\\report.md\n", logs);
	PostMessageW(hwnd, WM_APP_DONE, ok, 0);
	return 0;
}

#include "pickers.h"

static const wchar_t *KEYS[NF] = { L"iso", L"compiler", L"dest" };
static void load_fields(void) {
	wchar_t v[MAX_PATH], t[MAX_PATH];
	for (int i = 0; i < NF; i++) { GetPrivateProfileStringW(L"setup", KEYS[i], L"", v, MAX_PATH, ini); SetWindowTextW(h_edit[i], v); }
	LANGID ui = PRIMARYLANGID(GetUserDefaultUILanguage());
	GetPrivateProfileStringW(L"setup", L"lang", ui == LANG_PORTUGUESE ? L"pt" : ui == LANG_SPANISH ? L"es" : ui == LANG_FRENCH ? L"fr" : ui == LANG_GERMAN ? L"de" : ui == LANG_ITALIAN ? L"it" : ui == LANG_JAPANESE ? L"ja" : L"en", v, 8, ini);
	for (int i = 0; i < LANGS; i++) { SendMessageW(lang, CB_ADDSTRING, 0, (LPARAM)languages[i].name); if (!_wcsicmp(v, languages[i].code)) T = &languages[i]; }
	SendMessageW(lang, CB_SETCURSEL, T - languages, 0);
	if (!GetWindowTextLengthW(h_edit[F_DEST])) { full(L"..\\game", t); SetWindowTextW(h_edit[F_DEST], t); }
}
static void save_fields(void) {
	wchar_t v[MAX_PATH];
	for (int i = 0; i < NF; i++) { get_text(i, v, MAX_PATH); WritePrivateProfileStringW(L"setup", KEYS[i], v, ini); }
	WritePrivateProfileStringW(L"setup", L"lang", T->code, ini);
}

#include "window.h"
