/*
 * xtrafetch: download Qualcomm/Google XTRA3 GNSS predicted-orbit data directly on-device
 * and ask the kernel GNSS bridge (1307, kern.sweet_loc_reload) to re-read /var/local/loc.on.
 *
 * Usage:
 *   xtrafetch            one-shot: download if missing or older than 24 h (allows cell if >= 72 h or missing)
 *   xtrafetch --force    one-shot: download regardless of current file age
 *   xtrafetch --wifi     one-shot: require non-cellular (Wi-Fi) access
 *   xtrafetch --daemon   loop for launchd (org.iosonpixel.xtrafetch): daily refresh, Wi-Fi preferred,
 *                        cellular fallback after 72 h, exponential backoff on failure.
 */
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define XTRA_DIR            "/var/local/xtra"
#define XTRA_PATH           "/var/local/xtra/xtra3.bin"
#define XTRA_TMP_PATH       "/var/local/xtra/xtra3.bin.tmp"
#define LOC_ON_PATH         "/var/local/loc.on"

#define XTRA_MIN_BYTES      64
#define XTRA_MAX_BYTES      (400 * 1024)
#define REFRESH_AGE_S       (24 * 3600)
#define CELL_FALLBACK_AGE_S (72 * 3600)
#define MAX_SLEEP_CHUNK_S   (6 * 3600)

static const char *kXtraUrls[] = {
	"https://path1.xtracloud.net/xtra3Mgrbeji.bin",
	"https://path2.xtracloud.net/xtra3Mgrbeji.bin",
	"https://path3.xtracloud.net/xtra3Mgrbeji.bin",
};
static const int kNumUrls = (int)(sizeof(kXtraUrls) / sizeof(kXtraUrls[0]));

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_msg(const char *fmt, ...)
{
	time_t now = time(NULL);
	struct tm tm;
	char ts[32];
	gmtime_r(&now, &tm);
	strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tm);
	fprintf(stderr, "[%s] xtrafetch: ", ts);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

/* Returns file age in seconds, or -1 if missing/unreadable/clock-behind. */
static long file_age_seconds(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0)
		return -1;
	if (st.st_size < XTRA_MIN_BYTES || st.st_size > XTRA_MAX_BYTES)
		return -1;
	time_t now = time(NULL);
	if (now < 1700000000) /* clock not synced yet */
		return -1;
	if (st.st_mtime > now)
		return 0;
	return (long)(now - st.st_mtime);
}

static int atomic_write_file(const void *buf, size_t len)
{
	if (mkdir(XTRA_DIR, 0755) != 0 && errno != EEXIST) {
		log_msg("mkdir %s failed: %s", XTRA_DIR, strerror(errno));
		return -1;
	}
	int fd = open(XTRA_TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		log_msg("open %s failed: %s", XTRA_TMP_PATH, strerror(errno));
		return -1;
	}
	const uint8_t *p = (const uint8_t *)buf;
	size_t rem = len;
	while (rem > 0) {
		ssize_t w = write(fd, p, rem);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			log_msg("write failed: %s", strerror(errno));
			close(fd);
			unlink(XTRA_TMP_PATH);
			return -1;
		}
		p += w;
		rem -= (size_t)w;
	}
	if (fsync(fd) != 0)
		log_msg("fsync warning: %s", strerror(errno));
	fchmod(fd, 0644);
	close(fd);
	if (rename(XTRA_TMP_PATH, XTRA_PATH) != 0) {
		log_msg("rename to %s failed: %s", XTRA_PATH, strerror(errno));
		unlink(XTRA_TMP_PATH);
		return -1;
	}
	return 0;
}

static void trigger_kernel_reload(void)
{
	int one = 1;
	if (sysctlbyname("kern.sweet_loc_reload", NULL, NULL, &one, sizeof(one)) == 0)
		log_msg("poked kern.sweet_loc_reload=1");
	else
		log_msg("sysctl kern.sweet_loc_reload failed: %s", strerror(errno));
}

static int download_xtra(BOOL allow_cellular, int start_idx)
{
	@autoreleasepool {
		NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
		cfg.timeoutIntervalForRequest = 20;
		cfg.timeoutIntervalForResource = 30;
		cfg.allowsCellularAccess = allow_cellular;
		NSURLSession *sess = [NSURLSession sessionWithConfiguration:cfg];

		for (int attempt = 0; attempt < kNumUrls && !g_stop; attempt++) {
			const char *urlStr = kXtraUrls[(start_idx + attempt) % kNumUrls];
			NSURL *url = [NSURL URLWithString:@(urlStr)];
			__block NSData *gotData = nil;
			__block NSInteger statusCode = 0;
			__block NSError *gotErr = nil;
			dispatch_semaphore_t sem = dispatch_semaphore_create(0);

			NSURLSessionDataTask *task = [sess dataTaskWithURL:url
				completionHandler:^(NSData *d, NSURLResponse *r, NSError *err) {
					if ([r isKindOfClass:[NSHTTPURLResponse class]])
						statusCode = ((NSHTTPURLResponse *)r).statusCode;
					gotData = d;
					gotErr = err;
					dispatch_semaphore_signal(sem);
				}];
			[task resume];
			dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(35 * NSEC_PER_SEC));
			if (dispatch_semaphore_wait(sem, deadline) != 0) {
				[task cancel];
				log_msg("timeout %s (cell=%d)", urlStr, allow_cellular ? 1 : 0);
				continue;
			}
			if (gotErr) {
				log_msg("error %s (cell=%d): %s", urlStr, allow_cellular ? 1 : 0,
				        gotErr.localizedDescription.UTF8String);
				continue;
			}
			if (statusCode != 200) {
				log_msg("HTTP %ld from %s", (long)statusCode, urlStr);
				continue;
			}
			if (gotData.length < XTRA_MIN_BYTES || gotData.length > XTRA_MAX_BYTES) {
				log_msg("bad size %lu from %s", (unsigned long)gotData.length, urlStr);
				continue;
			}
			if (atomic_write_file(gotData.bytes, gotData.length) == 0) {
				log_msg("saved %lu bytes from %s (cell=%d) -> %s",
				        (unsigned long)gotData.length, urlStr,
				        allow_cellular ? 1 : 0, XTRA_PATH);
				[sess invalidateAndCancel];
				trigger_kernel_reload();
				return 0;
			}
		}
		[sess invalidateAndCancel];
	}
	return -1;
}

static void sleep_interruptible(unsigned int secs)
{
	while (secs > 0 && !g_stop) {
		unsigned int chunk = secs > 60 ? 60 : secs;
		sleep(chunk);
		secs -= chunk;
	}
}

int main(int argc, char **argv)
{
	BOOL daemon_mode = NO;
	BOOL force_mode = NO;
	BOOL wifi_only = NO;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--daemon") == 0)
			daemon_mode = YES;
		else if (strcmp(argv[i], "--force") == 0)
			force_mode = YES;
		else if (strcmp(argv[i], "--wifi") == 0)
			wifi_only = YES;
		else {
			fprintf(stderr, "usage: xtrafetch [--force] [--wifi] [--daemon]\n");
			return 2;
		}
	}

	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	if (!daemon_mode) {
		long age = file_age_seconds(XTRA_PATH);
		if (!force_mode && age >= 0 && age < REFRESH_AGE_S) {
			log_msg("fresh (%ld s old < %d s), skipping", age, REFRESH_AGE_S);
			return 0;
		}
		if (download_xtra(NO, 0) == 0)
			return 0;
		if (!wifi_only && (force_mode || age < 0 || age >= CELL_FALLBACK_AGE_S)) {
			if (download_xtra(YES, 1) == 0)
				return 0;
		}
		return 1;
	}

	log_msg("daemon start (refresh=%ds, cell_fallback=%ds)", REFRESH_AGE_S, CELL_FALLBACK_AGE_S);
	unsigned int backoff_s = 60;
	int url_idx = 0;

	while (!g_stop) {
		if (access(LOC_ON_PATH, F_OK) != 0) {
			sleep_interruptible(3600);
			continue;
		}
		long age = file_age_seconds(XTRA_PATH);
		if (age >= 0 && age < REFRESH_AGE_S) {
			unsigned int wait_s = (unsigned int)(REFRESH_AGE_S - age + 60);
			if (wait_s > MAX_SLEEP_CHUNK_S)
				wait_s = MAX_SLEEP_CHUNK_S;
			backoff_s = 60;
			sleep_interruptible(wait_s);
			continue;
		}
		/* Prefer Wi-Fi first; allow cellular only if missing or >= 72 h old. */
		int rc = download_xtra(NO, url_idx);
		if (rc != 0 && (age < 0 || age >= CELL_FALLBACK_AGE_S))
			rc = download_xtra(YES, (url_idx + 1) % kNumUrls);
		url_idx = (url_idx + 1) % kNumUrls;

		if (rc == 0) {
			backoff_s = 60;
			sleep_interruptible(MAX_SLEEP_CHUNK_S);
		} else {
			log_msg("retry in %u s", backoff_s);
			sleep_interruptible(backoff_s);
			backoff_s = backoff_s < 14400 ? backoff_s * 2 : 14400;
		}
	}
	log_msg("daemon stop");
	return 0;
}
