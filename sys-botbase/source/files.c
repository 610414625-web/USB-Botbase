// SD card file commands for the USB/Wi-Fi botbase build (ported from masagrator/sys-botbase 2.6-files-kill).
// Paths are sdmc:/... or /... (no spaces).
// Replies (text protocol, same on both transports):
//   fileList <dir>               -> one line per entry "D <name>" or "F <size> <name>", then one empty line
//   fileSize <path>              -> "<size>\n" or "-1\n"
//   fileRead <path> [off] [len]  -> "<n>\n" then n raw bytes ("-1\n" on error); len 0 / omitted = to end of file
//   fileWrite <path> <size>      -> then send <size> raw bytes; reply "ok <n>\n" or "err <n>\n" (file truncated / created)
//   fileAppend <path> <size>     -> like fileWrite, appends
//   fileDelete <path>, fileMkdir <path>, fileRename <from> <to> -> "ok\n" or "err\n"
// Over USB every "<...>\n" reply and each raw chunk is its own response frame; over TCP they go
// straight to stdout (which the Wi-Fi loop dup2()s onto the client socket).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <switch.h>
#include "util.h"
#include "files.h"
#include "commands.h"

extern bool usb;   // main.c

// Upload chunk size: MUST be 0x1000-aligned (libnx usbCommsRead() posts 0x1000-byte transfers from
// its internal buffer when the destination pointer is not page-aligned, so a bigger host write gets
// dropped and the module hangs waiting for the rest). Host and device use the same deterministic
// chunking: first chunk = min(remaining, CHUNK), next = min(remaining, CHUNK), ...
#define CHUNK 0x4000

static bool sdReady = false;

static bool sdMount(void)
{
    if (sdReady)
        return true;
    if (R_FAILED(fsInitialize()))
        return false;
    if (R_FAILED(fsdevMountSdmc()))
        return false;
    sdReady = true;
    return true;
}

static const char* sdPath(const char* p, char* out, size_t n)
{
    if (!strncmp(p, "sdmc:", 5))
        snprintf(out, n, "%s", p);
    else
        snprintf(out, n, "sdmc:%s%s", p[0] == '/' ? "" : "/", p);
    return out;
}

static void sendFrame(const void* data, size_t size)
{
    USBResponse r;
    r.size = size;
    r.data = (void*)data;
    sendUsbResponse(r);
}

void botReply(const char* s)
{
    if (usb)
    {
        sendFrame(s, strlen(s));
    }
    else
    {
        printf("%s", s);
        fflush(stdout);
    }
}

static void replyRaw(const u8* data, size_t n)
{
    if (n == 0)
        return;
    if (usb)
    {
        sendFrame(data, n);
        return;
    }
    fflush(stdout);
    size_t off = 0;
    while (off < n)
    {
        ssize_t w = write(STDOUT_FILENO, data + off, n - off);
        if (w <= 0)
            break;
        off += (size_t)w;
    }
}

static size_t recvAll(u8* buf, size_t want)
{
    if (usb)
    {
        // buf is page-aligned and want equals the chunk the host writes: one transfer, one call.
        return usbCommsRead(buf, want);
    }
    size_t total = 0;
    while (total < want)
    {
        ssize_t r = recv(STDOUT_FILENO, (char*)buf + total, want - total, 0);
        if (r <= 0)
            break;
        total += (size_t)r;
    }
    return total;
}

static void cmdList(const char* path)
{
    size_t cap = 0x1000, len = 0;
    char* out = malloc(cap);
    if (!out)
    {
        botReply("err mem\n");
        return;
    }
    DIR* d = opendir(path);
    if (d)
    {
        struct dirent* e;
        char line[FS_MAX_PATH + 64], full[FS_MAX_PATH * 2];
        while ((e = readdir(d)) != NULL)
        {
            if (e->d_type == DT_DIR)
                snprintf(line, sizeof line, "D %s\n", e->d_name);
            else
            {
                struct stat st;
                snprintf(full, sizeof full, "%s/%s", path, e->d_name);
                long long sz = stat(full, &st) == 0 ? (long long)st.st_size : -1;
                snprintf(line, sizeof line, "F %lld %s\n", sz, e->d_name);
            }
            size_t ll = strlen(line);
            if (len + ll + 2 > cap)
            {
                size_t ncap = cap * 2;
                char* grown = realloc(out, ncap);
                if (!grown)
                    break;
                out = grown;
                cap = ncap;
            }
            memcpy(out + len, line, ll);
            len += ll;
        }
        closedir(d);
    }
    out[len++] = '\n';
    out[len] = 0;
    botReply(out);
    free(out);
}

static void cmdRead(const char* path, u64 off, u64 len)
{
    char line[32];
    FILE* f = fopen(path, "rb");
    if (!f)
    {
        botReply("-1\n");
        return;
    }
    fseek(f, 0, SEEK_END);
    u64 size = (u64)ftell(f);
    if (off > size)
        off = size;
    if (len == 0 || len > size - off)
        len = size - off;
    fseek(f, (long)off, SEEK_SET);
    snprintf(line, sizeof line, "%lu\n", (unsigned long)len);
    botReply(line);
    u8* buf = malloc(CHUNK);
    u64 left = len;
    while (left && buf)
    {
        size_t want = left < CHUNK ? (size_t)left : CHUNK;
        size_t got = fread(buf, 1, want, f);
        if (got < want)
            memset(buf + got, 0, want - got);  // the length was announced: pad if the file shrank meanwhile
        replyRaw(buf, want);
        left -= want;
    }
    free(buf);
    fclose(f);
}

static void cmdWrite(const char* path, u64 size, bool append)
{
    char line[48];
    FILE* f = fopen(path, append ? "ab" : "wb");
    u8* buf = aligned_alloc(0x1000, CHUNK);   // page-aligned: see CHUNK comment
    u64 left = size, written = 0;
    while (left && buf)
    {
        size_t want = left < CHUNK ? (size_t)left : CHUNK;
        size_t r = recvAll(buf, want);
        if (r == 0)
            break;
        if (f)
            written += fwrite(buf, 1, r, f);
        left -= r;
    }
    free(buf);
    bool ok = (f != NULL) && (written == size);
    if (f)
        fclose(f);
    snprintf(line, sizeof line, "%s %lu\n", ok ? "ok" : "err", (unsigned long)written);
    botReply(line);
}

bool fileCommand(int argc, char** argv)
{
    if (argc < 1 || strncmp(argv[0], "file", 4))
        return false;
    const char* cmd = argv[0];
    char path[FS_MAX_PATH * 2], path2[FS_MAX_PATH * 2];

    if (argc < 2)
    {
        botReply("err args\n");
        return true;
    }
    if (!sdMount())
    {
        botReply("err sd\n");
        return true;
    }
    sdPath(argv[1], path, sizeof path);

    if (!strcmp(cmd, "fileList"))
    {
        cmdList(path);
    }
    else if (!strcmp(cmd, "fileSize"))
    {
        struct stat st;
        char line[32];
        snprintf(line, sizeof line, "%lld\n", stat(path, &st) == 0 ? (long long)st.st_size : -1LL);
        botReply(line);
    }
    else if (!strcmp(cmd, "fileRead"))
    {
        cmdRead(path, argc > 2 ? parseStringToInt(argv[2]) : 0, argc > 3 ? parseStringToInt(argv[3]) : 0);
    }
    else if (!strcmp(cmd, "fileWrite") || !strcmp(cmd, "fileAppend"))
    {
        if (argc != 3)
        {
            botReply("err args\n");
            return true;
        }
        cmdWrite(path, parseStringToInt(argv[2]), !strcmp(cmd, "fileAppend"));
    }
    else if (!strcmp(cmd, "fileDelete"))
    {
        botReply(remove(path) == 0 ? "ok\n" : "err\n");
    }
    else if (!strcmp(cmd, "fileMkdir"))
    {
        botReply(mkdir(path, 0777) == 0 ? "ok\n" : "err\n");
    }
    else if (!strcmp(cmd, "fileRename"))
    {
        if (argc != 3)
        {
            botReply("err args\n");
            return true;
        }
        sdPath(argv[2], path2, sizeof path2);
        botReply(rename(path, path2) == 0 ? "ok\n" : "err\n");
    }
    else
    {
        botReply("err unknown\n");
    }
    return true;
}
