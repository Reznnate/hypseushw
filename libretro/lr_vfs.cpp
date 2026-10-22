/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 HypseusHW contributors
 *
 * The frontend's file system for the engine.  See lr_vfs.h.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1 // fopencookie (glibc), funopen (bionic)
#endif

#include "lr_vfs.h"

#include <libretro.h>
#include <SDL3/SDL.h>

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <dirent.h>

#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// A frontend handle as a FILE*: glibc's fopencookie, bionic's funopen (from
// API 24, as funopen64).  Nowhere else, Windows in particular.
#if defined(__GLIBC__)
#define LR_VFS_FILE_WRAP 1
#elif defined(__ANDROID__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__) || \
    defined(__APPLE__)
#define LR_VFS_FILE_WRAP 1
#else
#define LR_VFS_FILE_WRAP 0
#endif

namespace {

const struct retro_vfs_interface *g_iface = nullptr;
unsigned g_version   = 0;
bool g_route_all     = false;
std::mutex g_mutex;        // g_cwd
std::string g_cwd;         // the virtual working directory, a frontend path
char g_cwd_out[4096];      // what lr_vfs_get_cwd() hands out

// ---------------------------------------------------------------------------
// The engine runs in a libco coroutine on the frontend's thread, on a stack
// of its own.  Android's runtime judges whether Java has stack left by the
// thread's pthread stack bounds, so a call into the frontend's interface made
// from the coroutine's stack fails with a StackOverflowError as soon as it
// reaches Java (the Storage Access Framework backend).  Calls made from the
// coroutine therefore run on a helper thread, with the coroutine (and the
// frontend's thread under it) waiting for the result: synchronous file I/O,
// as before, one thread hop per call.  Calls from the core's own threads (the
// video decoder, the audio prefetch) and from the frontend's thread outside
// the coroutine run directly.
// ---------------------------------------------------------------------------
std::mutex g_io_mutex;
std::condition_variable g_io_cv;
std::function<void()> g_io_job;
bool g_io_done = false, g_io_quit = false;
std::thread g_io_thread;

void io_worker()
{
    std::unique_lock<std::mutex> l(g_io_mutex);
    for (;;)
    {
        g_io_cv.wait(l, [] { return g_io_job || g_io_quit; });
        if (!g_io_job) return;
        std::function<void()> job = std::move(g_io_job);
        g_io_job = nullptr;
        l.unlock();
        job();
        l.lock();
        g_io_done = true;
        g_io_cv.notify_all();
    }
}

template <class F> auto hop(F &&f) -> decltype(f())
{
    if (!lr_on_emu_stack()) return f();
    using R = decltype(f());
    R result{};
    int err = 0;
    std::unique_lock<std::mutex> l(g_io_mutex);
    if (!g_io_thread.joinable()) g_io_thread = std::thread(io_worker);
    g_io_done = false;
    g_io_job  = [&] {
        result = f();
        err    = errno;
    };
    g_io_cv.notify_all();
    g_io_cv.wait(l, [] { return g_io_done; });
    errno = err;
    return result;
}

void warn_once(bool *done, const char *fmt, const char *path)
{
    if (*done) return;
    *done = true;
    lr_vfs_log(fmt, path);
}

bool has_scheme(const char *p)
{
    if (!p) return false;
    size_t i = 0;
    while (p[i] && (isalnum((unsigned char)p[i]) || p[i] == '+' || p[i] == '-' || p[i] == '.')) ++i;
    // two letters at least: "C:/..." is a drive
    return i >= 2 && p[i] == ':' && p[i + 1] == '/' && p[i + 2] == '/';
}

bool is_absolute(const std::string &p)
{
    return !p.empty() && (p[0] == '/' || p[0] == '\\' || (p.size() > 1 && p[1] == ':'));
}

// "scheme://authority" of a frontend path, which stays as it is (for SAF the
// authority is the percent-encoded tree, with no '/' in it); the rest is a
// plain directory hierarchy whose "." and ".." segments are folded here.
std::string normalize(const std::string &p)
{
    size_t root = p.find("://") + 3;
    size_t slash = p.find('/', root);
    if (slash == std::string::npos) return p;
    std::string out = p.substr(0, slash);
    std::vector<std::string> segs;
    size_t start = slash + 1;
    while (start <= p.size())
    {
        size_t end = p.find_first_of("/\\", start);
        if (end == std::string::npos) end = p.size();
        const std::string seg = p.substr(start, end - start);
        if (seg == "..")
        {
            if (!segs.empty()) segs.pop_back();
        }
        else if (!seg.empty() && seg != ".")
            segs.push_back(seg);
        start = end + 1;
    }
    for (const auto &s : segs) out += "/" + s;
    return out;
}

// The path as the frontend's functions get it.
std::string resolve(const char *path)
{
    if (!path || !*path) return std::string(); // an empty name stays one: not the directory
    std::string p = path;
    if (has_scheme(p.c_str())) return normalize(p);
    if (!is_absolute(p))
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (!g_cwd.empty()) return normalize(g_cwd + "/" + p);
    }
    return p;
}

bool routed(const std::string &resolved)
{
    if (has_scheme(resolved.c_str())) return true;
    // an empty name is an error wherever it goes: the C library's
    return !resolved.empty() && g_route_all && g_iface != nullptr;
}

// fopen's mode as the interface's flags
bool access_flags(const char *mode, unsigned *flags, bool *append)
{
    if (!mode || !*mode) return false;
    const bool plus = strchr(mode, '+') != nullptr;
    *append = false;
    switch (mode[0])
    {
    case 'r': *flags = plus ? (RETRO_VFS_FILE_ACCESS_READ_WRITE | RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING)
                            : RETRO_VFS_FILE_ACCESS_READ; break;
    case 'w': *flags = plus ? RETRO_VFS_FILE_ACCESS_READ_WRITE : RETRO_VFS_FILE_ACCESS_WRITE; break;
    case 'a': *flags = (plus ? RETRO_VFS_FILE_ACCESS_READ_WRITE : RETRO_VFS_FILE_ACCESS_WRITE) |
                       RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING;
              *append = true; break;
    default: return false;
    }
    return true;
}

// On the calling thread: the position after a seek (RetroArch's seek()
// returns 0 for success, not the position).
int64_t seek_raw(struct retro_vfs_file_handle *h, int64_t offset, int whence)
{
    int pos;
    switch (whence)
    {
    case SEEK_SET: pos = RETRO_VFS_SEEK_POSITION_START; break;
    case SEEK_CUR: pos = RETRO_VFS_SEEK_POSITION_CURRENT; break;
    case SEEK_END: pos = RETRO_VFS_SEEK_POSITION_END; break;
    default: return -1;
    }
    if (g_iface->seek(h, offset, pos) < 0) return -1;
    return g_iface->tell(h);
}

bool g_warned_no_vfs = false;
#if !LR_VFS_FILE_WRAP
bool g_warned_no_wrap = false;
#endif

} // namespace

struct lr_vfs_file
{
    struct retro_vfs_file_handle *h;
    std::mutex m; // lr_vfs_read_at
};

// ---------------------------------------------------------------------------
// Setup and paths
// ---------------------------------------------------------------------------

extern "C" void lr_vfs_init(const struct retro_vfs_interface *iface, unsigned version)
{
    g_iface   = version >= 3 ? iface : nullptr;
    g_version = g_iface ? version : 0;
}

extern "C" void lr_vfs_shutdown(void)
{
    {
        std::lock_guard<std::mutex> l(g_io_mutex);
        if (!g_io_thread.joinable()) return;
        g_io_quit = true;
        g_io_cv.notify_all();
    }
    g_io_thread.join();
    g_io_quit = false;
}

extern "C" unsigned lr_vfs_version(void) { return g_version; }

extern "C" void lr_vfs_set_route_all(bool on)
{
#if LR_VFS_FILE_WRAP
    g_route_all = on;
#else
    (void)on; // the C runtime cannot wrap a frontend handle: plain paths stay with it
    g_route_all = false;
#endif
}

extern "C" bool lr_vfs_route_all(void) { return g_route_all; }

extern "C" bool lr_vfs_is_scheme(const char *path) { return has_scheme(path); }

extern "C" bool lr_vfs_routed(const char *path) { return routed(resolve(path)); }

extern "C" bool lr_vfs_resolve(const char *path, char *out, size_t outsize)
{
    const std::string r = resolve(path);
    if (outsize) snprintf(out, outsize, "%s", r.c_str());
    return routed(r);
}

extern "C" void lr_vfs_set_cwd(const char *dir)
{
    std::lock_guard<std::mutex> l(g_mutex);
    g_cwd = dir && has_scheme(dir) ? normalize(dir) : std::string();
}

extern "C" const char *lr_vfs_get_cwd(void)
{
    std::lock_guard<std::mutex> l(g_mutex);
    snprintf(g_cwd_out, sizeof(g_cwd_out), "%s", g_cwd.c_str());
    return g_cwd_out;
}

// ---------------------------------------------------------------------------
// The frontend's handle
// ---------------------------------------------------------------------------

static lr_vfs_file *open_resolved(const std::string &r, const char *mode)
{
    if (!g_iface)
    {
        warn_once(&g_warned_no_vfs, "The frontend offers no file system interface: cannot open %s", r.c_str());
        errno = ENOENT;
        return nullptr;
    }
    unsigned flags;
    bool append;
    if (!access_flags(mode, &flags, &append))
    {
        errno = EINVAL;
        return nullptr;
    }
    struct retro_vfs_file_handle *h = hop([&]() -> struct retro_vfs_file_handle * {
        struct retro_vfs_file_handle *h = g_iface->open(r.c_str(), flags, RETRO_VFS_FILE_ACCESS_HINT_NONE);
        // "a" on a file that does not exist yet creates it
        if (!h && append)
            h = g_iface->open(r.c_str(), flags & ~RETRO_VFS_FILE_ACCESS_UPDATE_EXISTING,
                              RETRO_VFS_FILE_ACCESS_HINT_NONE);
        if (h && append) seek_raw(h, 0, SEEK_END);
        return h;
    });
    if (!h)
    {
        errno = (flags & RETRO_VFS_FILE_ACCESS_WRITE) ? EACCES : ENOENT;
        return nullptr;
    }
    lr_vfs_file *f = new lr_vfs_file;
    f->h = h;
    return f;
}

extern "C" lr_vfs_file *lr_vfs_open(const char *path, const char *mode)
{
    return open_resolved(resolve(path), mode);
}

extern "C" int64_t lr_vfs_size(lr_vfs_file *f)
{
    return f ? hop([&] { return g_iface->size(f->h); }) : -1;
}

extern "C" int64_t lr_vfs_tell(lr_vfs_file *f)
{
    return f ? hop([&] { return g_iface->tell(f->h); }) : -1;
}

extern "C" int64_t lr_vfs_seek(lr_vfs_file *f, int64_t offset, int whence)
{
    return f ? hop([&] { return seek_raw(f->h, offset, whence); }) : -1;
}

extern "C" int64_t lr_vfs_read(lr_vfs_file *f, void *buf, uint64_t len)
{
    return f ? hop([&] { return g_iface->read(f->h, buf, len); }) : -1;
}

extern "C" int64_t lr_vfs_read_at(lr_vfs_file *f, int64_t offset, void *buf, uint64_t len)
{
    if (!f) return -1;
    std::lock_guard<std::mutex> l(f->m);
    return hop([&]() -> int64_t {
        if (seek_raw(f->h, offset, SEEK_SET) < 0) return -1;
        return g_iface->read(f->h, buf, len);
    });
}

extern "C" int64_t lr_vfs_write(lr_vfs_file *f, const void *buf, uint64_t len)
{
    return f ? hop([&] { return g_iface->write(f->h, buf, len); }) : -1;
}

extern "C" int lr_vfs_close(lr_vfs_file *f)
{
    if (!f) return -1;
    const int r = hop([&] { return g_iface->close(f->h); });
    delete f;
    return r;
}

static int vfs_flush(lr_vfs_file *f)
{
    return hop([&] { return g_iface->flush(f->h); });
}

// ---------------------------------------------------------------------------
// FILE*
// ---------------------------------------------------------------------------

#if LR_VFS_FILE_WRAP
#if defined(__GLIBC__)
static ssize_t ck_read(void *c, char *buf, size_t n)
{
    const int64_t r = lr_vfs_read((lr_vfs_file *)c, buf, n);
    return r < 0 ? -1 : (ssize_t)r;
}
static ssize_t ck_write(void *c, const char *buf, size_t n)
{
    const int64_t r = lr_vfs_write((lr_vfs_file *)c, buf, n);
    return r < 0 ? 0 : (ssize_t)r; // 0 is the error return here
}
static int ck_seek(void *c, off64_t *pos, int whence)
{
    const int64_t r = lr_vfs_seek((lr_vfs_file *)c, *pos, whence);
    if (r < 0) return -1;
    *pos = r;
    return 0;
}
static int ck_close(void *c)
{
    lr_vfs_close((lr_vfs_file *)c);
    return 0;
}

static FILE *wrap(lr_vfs_file *f, const char *mode)
{
    cookie_io_functions_t fns = {ck_read, ck_write, ck_seek, ck_close};
    return fopencookie(f, mode, fns);
}
#else
static int fo_read(void *c, char *buf, int n)
{
    const int64_t r = lr_vfs_read((lr_vfs_file *)c, buf, (uint64_t)n);
    return r < 0 ? -1 : (int)r;
}
static int fo_write(void *c, const char *buf, int n)
{
    const int64_t r = lr_vfs_write((lr_vfs_file *)c, buf, (uint64_t)n);
    return r < 0 ? -1 : (int)r;
}
#if defined(__ANDROID__)
typedef fpos64_t lr_fpos_t;
#else
typedef fpos_t lr_fpos_t;
#endif
static lr_fpos_t fo_seek(void *c, lr_fpos_t off, int whence)
{
    const int64_t r = lr_vfs_seek((lr_vfs_file *)c, (int64_t)off, whence);
    return r < 0 ? (lr_fpos_t)-1 : (lr_fpos_t)r;
}
static int fo_close(void *c)
{
    lr_vfs_close((lr_vfs_file *)c);
    return 0;
}

static FILE *wrap(lr_vfs_file *f, const char *mode)
{
    (void)mode;
#if defined(__ANDROID__)
    return funopen64(f, fo_read, fo_write, fo_seek, fo_close);
#else
    return funopen(f, fo_read, fo_write, fo_seek, fo_close);
#endif
}
#endif
#endif // LR_VFS_FILE_WRAP

extern "C" FILE *lr_fopen(const char *path, const char *mode)
{
    const std::string r = resolve(path);
    if (!routed(r)) return fopen(r.c_str(), mode);
#if LR_VFS_FILE_WRAP
    lr_vfs_file *f = open_resolved(r, mode);
    if (!f) return nullptr;
    FILE *fp = wrap(f, mode);
    if (!fp)
    {
        lr_vfs_close(f);
        errno = ENOMEM;
    }
    return fp;
#else
    warn_once(&g_warned_no_wrap, "Frontend paths are not supported on this platform: cannot open %s", r.c_str());
    errno = ENOENT;
    return nullptr;
#endif
}

extern "C" FILE *lr_fopen64(const char *path, const char *mode) { return lr_fopen(path, mode); }

extern "C" FILE *lr_freopen(const char *path, const char *mode, FILE *stream)
{
    if (!stream) return lr_fopen(path, mode);
    const std::string r = resolve(path);
#if LR_VFS_FILE_WRAP
    // a wrapped stream has no descriptor; the C library cannot reopen it
    if (fileno(stream) < 0 || routed(r))
    {
        fclose(stream);
        return lr_fopen(path, mode);
    }
#endif
    return freopen(r.c_str(), mode, stream);
}

extern "C" int64_t lr_fsize(FILE *f)
{
    if (!f) return -1;
#if defined(_WIN32)
    const __int64 cur = _ftelli64(f);
    if (cur < 0 || _fseeki64(f, 0, SEEK_END) != 0) return -1;
    const __int64 end = _ftelli64(f);
    _fseeki64(f, cur, SEEK_SET);
    return end;
#elif defined(__GLIBC__) || defined(__ANDROID__)
    const off64_t cur = ftello64(f);
    if (cur < 0 || fseeko64(f, 0, SEEK_END) != 0) return -1;
    const off64_t end = ftello64(f);
    fseeko64(f, cur, SEEK_SET);
    return end;
#else
    const off_t cur = ftello(f);
    if (cur < 0 || fseeko(f, 0, SEEK_END) != 0) return -1;
    const off_t end = ftello(f);
    fseeko(f, cur, SEEK_SET);
    return end;
#endif
}

// ---------------------------------------------------------------------------
// stat, mkdir, remove, rename, chdir
// ---------------------------------------------------------------------------

extern "C" int lr_stat(const char *path, struct stat *st)
{
    const std::string r = resolve(path);
    if (!routed(r)) return stat(r.c_str(), st);
    if (!g_iface || !g_iface->stat)
    {
        warn_once(&g_warned_no_vfs, "The frontend offers no file system interface: cannot open %s", r.c_str());
        errno = ENOENT;
        return -1;
    }
    int64_t size = 0;
    const int flags = hop([&]() -> int {
        if (g_version >= 4 && g_iface->stat_64) return g_iface->stat_64(r.c_str(), &size);
        int32_t size32 = 0;
        const int fl   = g_iface->stat(r.c_str(), &size32);
        size           = size32;
        return fl;
    });
    if (!(flags & RETRO_VFS_STAT_IS_VALID))
    {
        errno = ENOENT;
        return -1;
    }
    memset(st, 0, sizeof(*st));
    st->st_mode = (flags & RETRO_VFS_STAT_IS_DIRECTORY) ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    st->st_size = (decltype(st->st_size))size;
    return 0;
}

extern "C" int lr_mkdir(const char *path)
{
    const std::string r = resolve(path);
    if (!routed(r))
    {
#ifdef _WIN32
        return _mkdir(r.c_str());
#else
        return mkdir(r.c_str(), 0775);
#endif
    }
    if (!g_iface || !g_iface->mkdir)
    {
        errno = ENOENT;
        return -1;
    }
    const int rc = hop([&] { return g_iface->mkdir(r.c_str()); });
    if (rc == 0) return 0;
    errno = rc == -2 ? EEXIST : EACCES;
    return -1;
}

extern "C" int lr_remove(const char *path)
{
    const std::string r = resolve(path);
    if (!routed(r)) return remove(r.c_str());
    if (g_iface && hop([&] { return g_iface->remove(r.c_str()); }) == 0) return 0;
    errno = ENOENT;
    return -1;
}

extern "C" int lr_rename(const char *from, const char *to)
{
    const std::string a = resolve(from), b = resolve(to);
    if (!routed(a) && !routed(b)) return rename(a.c_str(), b.c_str());
    if (g_iface && hop([&] { return g_iface->rename(a.c_str(), b.c_str()); }) == 0) return 0;
    errno = EACCES; // the SAF backend has no rename
    return -1;
}

extern "C" int lr_chdir(const char *dir)
{
    const std::string r = resolve(dir);
    if (has_scheme(r.c_str()))
    {
        struct stat st;
        if (lr_stat(r.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        {
            errno = ENOENT;
            return -1;
        }
        std::lock_guard<std::mutex> l(g_mutex);
        g_cwd = r;
        return 0;
    }
#ifdef _WIN32
    const int rc = _chdir(r.c_str());
#else
    const int rc = chdir(r.c_str());
#endif
    if (rc == 0)
    {
        std::lock_guard<std::mutex> l(g_mutex);
        g_cwd.clear();
    }
    return rc;
}

extern "C" char *lr_getcwd(char *buf, size_t size)
{
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (!g_cwd.empty())
        {
            if (g_cwd.size() + 1 > size)
            {
                errno = ERANGE;
                return nullptr;
            }
            memcpy(buf, g_cwd.c_str(), g_cwd.size() + 1);
            return buf;
        }
    }
#ifdef _WIN32
    return _getcwd(buf, (int)size);
#else
    return getcwd(buf, size);
#endif
}

// ---------------------------------------------------------------------------
// Directories
// ---------------------------------------------------------------------------

struct lr_dir
{
    struct retro_vfs_dir_handle *h = nullptr; // the frontend's, or
    DIR *d = nullptr;                          // the C library's
    std::string path;                          // as opened
    int dots = 0;                              // "." and ".." handed out
    std::string name;
    bool is_dir = false;
};

extern "C" lr_dir *lr_opendir(const char *path)
{
    const std::string r = resolve(path);
    lr_dir *d = new lr_dir;
    d->path   = r;
    if (!routed(r))
    {
        d->d = opendir(r.c_str());
        if (d->d) return d;
    }
    else if (g_iface && g_iface->opendir)
    {
        d->h = hop([&] { return g_iface->opendir(r.c_str(), true); });
        if (d->h) return d;
    }
    delete d;
    errno = ENOENT;
    return nullptr;
}

extern "C" const char *lr_readdir(lr_dir *d, bool *is_dir)
{
    if (!d) return nullptr;
    if (d->h)
    {
        // the frontend lists no dot entries
        if (d->dots < 2)
        {
            d->name   = d->dots == 0 ? "." : "..";
            d->is_dir = true;
            ++d->dots;
        }
        else
        {
            const bool more = hop([&]() -> bool {
                if (!g_iface->readdir(d->h)) return false;
                const char *n = g_iface->dirent_get_name(d->h);
                if (!n) return false;
                d->name   = n;
                d->is_dir = g_iface->dirent_is_dir(d->h);
                return true;
            });
            if (!more) return nullptr;
        }
    }
    else
    {
        struct dirent *e = readdir(d->d);
        if (!e) return nullptr;
        d->name = e->d_name;
        struct stat st;
        d->is_dir = stat((d->path + "/" + d->name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    if (is_dir) *is_dir = d->is_dir;
    return d->name.c_str();
}

extern "C" void lr_closedir(lr_dir *d)
{
    if (!d) return;
    if (d->h) hop([&] { return g_iface->closedir(d->h); });
    if (d->d) closedir(d->d);
    delete d;
}

// ---------------------------------------------------------------------------
// SDL stream
// ---------------------------------------------------------------------------

static Sint64 io_size(void *u) { return lr_vfs_size((lr_vfs_file *)u); }

static Sint64 io_seek(void *u, Sint64 offset, SDL_IOWhence whence)
{
    const int w = whence == SDL_IO_SEEK_SET ? SEEK_SET : whence == SDL_IO_SEEK_CUR ? SEEK_CUR : SEEK_END;
    return lr_vfs_seek((lr_vfs_file *)u, offset, w);
}

static size_t io_read(void *u, void *ptr, size_t size, SDL_IOStatus *status)
{
    const int64_t r = lr_vfs_read((lr_vfs_file *)u, ptr, size);
    if (r < 0)
    {
        *status = SDL_IO_STATUS_ERROR;
        return 0;
    }
    if (r == 0) *status = SDL_IO_STATUS_EOF;
    return (size_t)r;
}

static size_t io_write(void *u, const void *ptr, size_t size, SDL_IOStatus *status)
{
    const int64_t r = lr_vfs_write((lr_vfs_file *)u, ptr, size);
    if (r < 0)
    {
        *status = SDL_IO_STATUS_ERROR;
        return 0;
    }
    return (size_t)r;
}

static bool io_flush(void *u, SDL_IOStatus *status)
{
    if (vfs_flush((lr_vfs_file *)u) == 0) return true;
    *status = SDL_IO_STATUS_ERROR;
    return false;
}

static bool io_close(void *u)
{
    return lr_vfs_close((lr_vfs_file *)u) == 0;
}

extern "C" SDL_IOStream *lr_vfs_open_io(const char *path, const char *mode)
{
    lr_vfs_file *f = lr_vfs_open(path, mode);
    if (!f)
    {
        SDL_SetError("Could not open %s", path ? path : "(null)");
        return nullptr;
    }
    SDL_IOStreamInterface iface;
    SDL_INIT_INTERFACE(&iface);
    iface.size  = io_size;
    iface.seek  = io_seek;
    iface.read  = io_read;
    iface.write = io_write;
    iface.flush = io_flush;
    iface.close = io_close;
    SDL_IOStream *io = SDL_OpenIO(&iface, f);
    if (!io) lr_vfs_close(f);
    return io;
}
