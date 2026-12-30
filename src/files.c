/* Shared file I/O for the native driver and embedded frontends. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#include <sys/stat.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#endif
#include "files.h"

char *read_file(InputFile input, size_t *length) {
    FILE *file = input.stream;
    Buffer bytes = {0};
    if (!file) {
        fprintf(stderr, "error: cannot open %s\n", input.path);
        return NULL;
    }
    /* Read archives straight into their final buffer. Ask for one extra
     * byte to detect growth. Streams and changing files keep growing. */
#ifdef _WIN32
    int64_t size = _filelengthi64(_fileno(file));
#else
    struct stat info;
    int64_t size = fstat(fileno(file), &info) == 0 ? info.st_size : 0;
#endif
    size_t chunk = size > 0 && (uint64_t)size < SIZE_MAX - 1 ? (size_t)size + 1 : 16384;
    for (;;) {
        char *tail = buffer_extend(&bytes, chunk);
        size_t got = fread(tail, 1, chunk, file);
        if (got < chunk) {
            bytes.length -= chunk - got;
            tail[got] = 0;
            break;
        }
        chunk = 16384;
    }
    if (ferror(file)) {
        fprintf(stderr, "error: cannot read %s\n", input.path);
        free(bytes.data);
        bytes = (Buffer){0};
    }
    fclose(file);
    *length = bytes.length;
    return bytes.data;
}

static int write_bytes(FILE *file, const char *path, const char *text, size_t length) {
    int ok = file && fwrite(text, 1, length, file) == length;
    if (file && (path ? fclose(file) : fflush(file)) != 0) ok = 0;
    if (!ok) fprintf(stderr, "error: cannot write %s\n", path ? path : "output");
    return ok;
}

int write_output(const char *path, const char *text, size_t length) {
    return write_bytes(path ? fopen(path, "wb") : stdout, path, text, length);
}

#ifdef _WIN32
/* Avoid truncating a recently built image. Preserve existing behavior for
 * hard links, reparse points, special files and non-replaceable outputs. */
static bool replaceable(const char *path) {
    HANDLE h = CreateFileA(path, GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info;
    bool ok = GetFileInformationByHandle(h, &info) && info.nNumberOfLinks == 1 &&
              !(info.dwFileAttributes & ~(FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE));
    CloseHandle(h);
    return ok;
}
#endif

bool write_link_output(const char *path, const char *image, size_t length, bool shared) {
#ifdef _WIN32
    (void)shared;
    if (path && replaceable(path)) {
        char tmp[MAX_PATH];
        int n = snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, GetCurrentProcessId());
        FILE *file = n > 0 && n < MAX_PATH ? fopen(tmp, "wbx") : NULL;
        if (file) {
            bool written = write_bytes(file, path, image, length);
            // A just-exited process can briefly keep its image mapped.
            for (int i = 0; written && i < 4; i++) {
                if (MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) return true;
                DWORD error = GetLastError();
                if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED &&
                    error != ERROR_USER_MAPPED_FILE) break;
                if (i < 3) Sleep(1u << i);
            }
            remove(tmp);
            return written && write_output(path, image, length);
        }
    }
    return write_output(path, image, length);
#else
    if (!write_output(path, image, length)) return false;
    if (!shared) {
        struct stat info;
        if (stat(path, &info) || chmod(path, (info.st_mode & 0777) | ((info.st_mode & 0444) >> 2))) {
            fprintf(stderr, "error: cannot make %s executable\n", path);
            return false;
        }
    }
    return true;
#endif
}
