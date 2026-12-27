// SPDX-License-Identifier: MPL-2.0
// New 3DS file I/O and memory card directories, from src/platform/plat_unix.c.
// newlib on libctru gives POSIX files on sdmc:/ and romfs:/, so this is the
// Unix layer with three changes:
// * a relative path missing from the data folder (see SetDataDir in
//   3ds_os.c) is looked up in the .3dsx's romfs, so a title can ship its
//   read-only data inside the .3dsx;
// * a file's size in a directory comes with the directory, since looking each
//   file up on the SD card takes as long as opening it;
// * ioctl is not available.
#define _DEFAULT_SOURCE // solves DT_REG undeclared
#include "3ds_ctru.h"
#include <psyz.h>
#include <psyz/log.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <kernel.h>
#include <romio.h>
#include "../internal.h"

typedef struct {
    char name[256];
    int size;
} FoundFile;

static void populate_entry(struct DIRENTRY* dst, const FoundFile* src) {
    // TODO: names longer than 20 characters are not supported
    if (strlen(src->name) >= sizeof(dst->name) - 1) {
        WARNF("dir name '%s' will be truncated", src->name);
    }
    strncpy(dst->name, src->name, sizeof(dst->name) - 1);
    dst->name[sizeof(dst->name) - 1] = '\0';
    dst->attr = 0x10 | 0x40; // not sure what this is
    dst->size = src->size;
    dst->next = NULL;
    dst->system[0] = 0;
}

typedef struct {
    char base_dir[1024];
    FoundFile* entries;
    int entry_count;
    int current_index;
} DIRENTRY_RESERVED;
static DIRENTRY_RESERVED singleton_dir = {0};

static int compare_names(const void* a, const void* b) {
    return strcmp(((const FoundFile*)a)->name, ((const FoundFile*)b)->name);
}

// The size of the file readdir has just returned.
static int found_size(DIR* dir, const char* base_dir, const char* name) {
    char path[512];
    struct stat st = {0};
    // what libctru keeps for a directory on the SD card. The romfs has its own
    const archive_dir_t* found = dir->dirData->dirStruct;
    if (found->magic == ARCHIVE_DIRITER_MAGIC && found->index >= 0 &&
        (size_t)found->index < found->size) {
        // TODO: files bigger than 2GB should be excluded due to .size being an
        // int
        return (int)found->entry_data[found->index].fileSize;
    }
    snprintf(path, sizeof(path), "%s/%s", base_dir, name);
    if (stat(path, &st) != 0) {
        ERRORF("failed to stat '%s'", path);
    }
    return (int)st.st_size;
}

// All regular files of a directory in alphabetical order, or NULL.
static FoundFile* list_files(const char* base_dir, int* count) {
    FoundFile* files = NULL;
    struct dirent* entry;
    int n = 0, room = 0;
    DIR* dir = opendir(base_dir);
    *count = 0;
    if (!dir) {
        return NULL;
    }
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.' || entry->d_type != DT_REG) {
            continue;
        }
        if (n == room) {
            FoundFile* more = realloc(files, (room + 16) * sizeof(*files));
            if (!more) {
                ERRORF("no memory for the files of '%s'", base_dir);
                break;
            }
            files = more;
            room += 16;
        }
        strncpy(files[n].name, entry->d_name, sizeof(files[n].name) - 1);
        files[n].name[sizeof(files[n].name) - 1] = '\0';
        files[n].size = found_size(dir, base_dir, entry->d_name);
        n++;
    }
    closedir(dir);
    if (n) {
        qsort(files, n, sizeof(*files), compare_names);
    }
    *count = n;
    return files;
}

static bool is_filesearch_handle_open() {
    return singleton_dir.entries != NULL;
}
static void close_filesearch_handle() {
    if (is_filesearch_handle_open()) {
        free(singleton_dir.entries);
        singleton_dir.base_dir[0] = '\0';
        singleton_dir.entries = NULL;
        singleton_dir.entry_count = 0;
        singleton_dir.current_index = 0;
    }
}
static DIRENTRY_RESERVED* open_filesearch_handle(const char* basePath) {
    if (is_filesearch_handle_open()) {
        WARNF("previous firstfile at '%s' was not closed",
              singleton_dir.base_dir);
        close_filesearch_handle();
    }
    strncpy(
        singleton_dir.base_dir, basePath, sizeof(singleton_dir.base_dir) - 1);
    singleton_dir.base_dir[sizeof(singleton_dir.base_dir) - 1] = '\0';

    singleton_dir.entries =
        list_files(singleton_dir.base_dir, &singleton_dir.entry_count);
    if (!singleton_dir.entries) {
        return NULL;
    }
    singleton_dir.current_index = 0;
    return &singleton_dir;
}
static const FoundFile* read_filesearch_handle() {
    if (!singleton_dir.entries) {
        return NULL;
    }
    if (singleton_dir.current_index >= singleton_dir.entry_count) {
        close_filesearch_handle();
        return NULL;
    }
    return &singleton_dir.entries[singleton_dir.current_index++];
}
struct DIRENTRY* my_firstfile(char* dirPath, struct DIRENTRY* firstEntry) {
    char basePath[0x100];
    Psyz_AdjustPath(basePath, dirPath, sizeof(basePath));
    DEBUGF("opendir('%s')", basePath);
    DIRENTRY_RESERVED* handle = open_filesearch_handle(basePath);
    if (!handle) {
        return NULL;
    }
    const FoundFile* entry = read_filesearch_handle();
    if (!entry) {
        return NULL;
    }
    populate_entry(firstEntry, entry);
    return firstEntry;
}

struct DIRENTRY* my_nextfile(struct DIRENTRY* outEntry) {
    if (!outEntry) {
        return NULL;
    }
    const FoundFile* entry = read_filesearch_handle();
    if (!entry) {
        return NULL;
    }
    populate_entry(outEntry, entry);
    return outEntry;
}

long my_format(char* fs) {
    size_t path_end;
    char path[0x200];
    Psyz_AdjustPath(path, fs, sizeof(path));
    path_end = strlen(path);
    DEBUGF("format('%s')", fs);
    DIR* dir = opendir(path);
    if (!dir) {
        ERRORF("failed to open directory '%s'", path);
        return 0;
    }
    struct dirent* entry;
    while ((entry = readdir(dir)) != 0) {
        if (entry->d_type != DT_REG) {
            continue;
        }
        strncpy(path + path_end, entry->d_name, sizeof(path) - path_end - 1);
        path[sizeof(path) - 1] = '\0';
        if (remove(path)) {
            closedir(dir);
            return 0;
        }
    }
    closedir(dir);
    return 1;
}

long my_erase(char* path) {
    char adjPath[0x100];
    Psyz_AdjustPath(adjPath, path, sizeof(adjPath));

    DEBUGF("remove('%s')", adjPath);
    return remove(adjPath) == 0;
}

#undef open
#undef close
#undef lseek
#undef read
#undef write
#undef ioctl
#include <fcntl.h>
#include <unistd.h>

// "dir/file" -> "romfs:/dir/file" when that exists; returns non-zero then
static int RomfsPath(char* path, size_t len) {
    char alt[0x100];
    struct stat st;
    if (strchr(path, ':') || path[0] == '/') {
        return 0;
    }
    snprintf(alt, sizeof(alt), "romfs:/%s", path);
    if (stat(alt, &st) != 0 || strlen(alt) >= len) {
        return 0;
    }
    strcpy(path, alt);
    return 1;
}

int psyz_open(const char* devname, int flag) {
    int oflag = O_RDONLY;
    if (flag & FCREAT) {
        // as on Windows: creating implies writing
        flag |= FWRITE;
    }
    if ((flag & (FREAD | FWRITE)) == (FREAD | FWRITE)) {
        oflag = O_RDWR;
    } else if (flag & FREAD) {
        oflag = O_RDONLY;
    } else if (flag & FWRITE) {
        oflag = O_WRONLY;
    }
    if (flag & FNBLOCK) {
        DEBUGF("FNBLOCK ignored for %s", devname);
    }
    if (flag & FRLOCK) {
        DEBUGF("FRLOCK ignored for %s", devname);
    }
    if (flag & FWLOCK) {
        DEBUGF("FWLOCK ignored for %s", devname);
    }
    if (flag & FAPPEND) {
        oflag |= O_APPEND;
    }
    if (flag & FCREAT) {
        oflag |= O_CREAT;
    }
    if (flag & FTRUNC) {
        oflag |= O_TRUNC;
    }
    if (flag & FSCAN) {
        DEBUGF("FSCAN ignored for %s", devname);
    }
    if (flag & FRCOM) {
        DEBUGF("FRCOM ignored for %s", devname);
    }
    if (flag & FNBUF) {
        DEBUGF("FNBUF ignored for %s", devname);
    }
    if (flag & 0x10000) {
        DEBUGF("0x10000 ignored for %s", devname);
    }

    char path[0x100];
    Psyz_AdjustPath(path, devname, sizeof(path));
    if (oflag & O_CREAT) {
        return open_card_fd(
            open(path, oflag | O_TRUNC, 0644), devname, flag); // as creat()
    } else {
        // A lookup on the SD card takes as long as an open, so open first and
        // ask what is wrong only after that failed.
        int fd = open(path, oflag);
        if (fd < 0 && RomfsPath(path, sizeof(path))) {
            DEBUGF("'%s' read from the romfs", devname);
            fd = open(path, oflag);
        }
        if (fd < 0) {
            struct stat st;
            if (stat(path, &st) != 0) {
                WARNF("path '%s' mapped from '%s' not found", path, devname);
            } else if (st.st_mode & S_IFDIR) {
                WARNF(
                    "path '%s' mapped from '%s' is a directory", path, devname);
            } else {
                WARNF("path '%s' mapped from '%s' can't be opened", path,
                      devname);
            }
            return -1;
        }
        return open_card_fd(fd, devname, flag);
    }
}
int psyz_close(int fd) {
    close_card_fd(fd);
    return (int)close((int)fd);
}
unsigned long psyz_lseek(int fd, unsigned int offset, int flag) {
    return lseek(fd, (off_t)offset, flag);
}
long psyz_read(long fd, void* buf, long n) {
    long ret = (long)read((int)fd, buf, (size_t)n);
    raise_card_io_end((int)fd);
    return ret;
}
int psyz_write(int fd, char* buf, int n) {
    int ret = (int)write(fd, buf, (size_t)n);
    raise_card_io_end(fd);
    return ret;
}
long psyz_ioctl(int fd, int com, int arg) {
    WARNF("ioctl(%d, %d, %d) is not supported on the 3DS", fd, com, arg);
    return -1;
}
