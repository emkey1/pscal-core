#include "runtime_clipboard.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* Platform hooks; may be provided by the host (e.g., iOS/macOS bridge). */
int pscalPlatformClipboardSet(const char *utf8, size_t len) __attribute__((weak));
char *pscalPlatformClipboardGet(size_t *out_len) __attribute__((weak));

static pthread_mutex_t clipboard_fallback_lock = PTHREAD_MUTEX_INITIALIZER;
static char *clipboard_fallback = NULL;
static size_t clipboard_fallback_len = 0;

/* Default stubs when no platform implementation is linked. */
int pscalPlatformClipboardSet(const char *utf8, size_t len) {
	(void)utf8;
	(void)len;
	return -1;
}

char *pscalPlatformClipboardGet(size_t *out_len) {
	(void)out_len;
	return NULL;
}

int runtimeClipboardSet(const char *utf8, size_t len) {
	if (!utf8)
		return -1;
	if (pscalPlatformClipboardSet(utf8, len) == 0) {
		return 0;
	}
	char *text = (char *)malloc(len + 1);
	if (text) {
		memcpy(text, utf8, len);
		text[len] = '\0';
	}
	pthread_mutex_lock(&clipboard_fallback_lock);
	free(clipboard_fallback);
	clipboard_fallback = text;
	clipboard_fallback_len = text ? len : 0;
	pthread_mutex_unlock(&clipboard_fallback_lock);
	return text ? 0 : -1;
}

char *runtimeClipboardGet(size_t *out_len) {
	char *buf = pscalPlatformClipboardGet(out_len);
	if (buf)
		return buf;
	pthread_mutex_lock(&clipboard_fallback_lock);
	if (clipboard_fallback)
		buf = (char *)malloc(clipboard_fallback_len + 1);
	if (buf) {
		memcpy(buf, clipboard_fallback, clipboard_fallback_len + 1);
		if (out_len)
			*out_len = clipboard_fallback_len;
	}
	pthread_mutex_unlock(&clipboard_fallback_lock);
	return buf;
}
