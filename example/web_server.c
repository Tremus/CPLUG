// A dev server for the web standalone. Serves the Emscripten build folder and opens the page in the browser.
// CMakeLists.txt builds it as cplug_example_web, so VS Code's CMake Tools "Launch" button runs it. Building that
// target first builds cplug_example_app with the Wasm preset
//
//   cplug_example_web [port] [--no-open]
//
// The page needs cross-origin isolation for SharedArrayBuffer (pthreads, and the AudioWorklet sharing the wasm
// memory), so every response carries COOP/COEP. Opening the .html from disk or with a plain static server won't work
//
// WEB_SERVE_ROOT (the folder to serve) and WEB_SERVE_PAGE (the page to open) are compile definitions

#ifndef WEB_SERVE_ROOT
#error Define WEB_SERVE_ROOT
#endif
#ifndef WEB_SERVE_PAGE
#error Define WEB_SERVE_PAGE
#endif

#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS // fopen, sscanf
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET socket_t;
#define close_socket closesocket
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int socket_t;
#define INVALID_SOCKET (-1)
#define close_socket   close
#endif

// Windows in fopen uses the ANSI codepage, so we go through _wfopen
static FILE* fopen_utf8(const char* path, const char* mode)
{
#ifdef _WIN32
    wchar_t   wpath[1024];
    wchar_t   wmode[8];
    const int path_len = MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, (int)(sizeof(wpath) / sizeof(wpath[0])));
    const int mode_len = MultiByteToWideChar(CP_UTF8, 0, mode, -1, wmode, (int)(sizeof(wmode) / sizeof(wmode[0])));
    if (path_len == 0 || mode_len == 0)
        return NULL;
    return _wfopen(wpath, wmode);
#else
    return fopen(path, mode);
#endif
}

#define DEFAULT_PORT 8765

static bool send_all(socket_t s, const char* data, size_t len)
{
    while (len)
    {
        const int chunk = len > 65536 ? 65536 : (int)len;
        const int sent  = send(s, data, chunk, 0);
        if (sent <= 0)
            return false;
        data += sent;
        len  -= (size_t)sent;
    }
    return true;
}

static void send_status(socket_t s, const char* status)
{
    char      head[256];
    const int n = snprintf(
        head,
        sizeof(head),
        "HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\nCross-Origin-Opener-Policy: same-origin\r\n"
        "Cross-Origin-Embedder-Policy: require-corp\r\n\r\n",
        status);
    send_all(s, head, (size_t)n);
}

int main(int argc, char** argv)
{
    int  port         = DEFAULT_PORT;
    bool open_browser = true;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--no-open") == 0)
            open_browser = false;
        else
            port = atoi(argv[i]);
    }

#ifdef _WIN32
    {
        WSADATA   wsa;
        const int err = WSAStartup(MAKEWORD(2, 2), &wsa);
        if (err != 0)
        {
            fprintf(stderr, "WSAStartup failed: %d\n", err);
            return 1;
        }
    }
#else
    // A browser closing a connection mid-file must not kill the server
    signal(SIGPIPE, SIG_IGN);
#endif

    // Check the build exists before serving it
    {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", WEB_SERVE_ROOT, WEB_SERVE_PAGE);
        FILE* f = fopen_utf8(path, "rb");
        if (!f)
        {
            fprintf(stderr, "%s not found. Build the Wasm preset first\n", path);
            return 1;
        }
        fclose(f);
    }

    socket_t listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET)
    {
        fprintf(stderr, "socket() failed\n");
        return 1;
    }
#ifndef _WIN32
    // Restarting straight after Ctrl+C would otherwise fail while the old socket is in TIME_WAIT. Not on Windows,
    // where SO_REUSEADDR lets another process steal the port
    {
        const int yes = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof(yes));
    }
#endif
    {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons((unsigned short)port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // This machine only

        const int bound = bind(listener, (struct sockaddr*)&addr, sizeof(addr));
        if (bound != 0)
        {
            fprintf(
                stderr,
                "Can't listen on port %d. Is another server running? Pass another port as the first argument\n",
                port);
            return 1;
        }
        const int listening = listen(listener, 16);
        if (listening != 0)
        {
            fprintf(stderr, "listen() failed\n");
            return 1;
        }
    }

    {
        char url[256];
        snprintf(url, sizeof(url), "http://127.0.0.1:%d/%s", port, WEB_SERVE_PAGE);
        printf("Serving %s\n%s\nCtrl+C to stop\n", WEB_SERVE_ROOT, url);
        fflush(stdout);

        char cmd[512];
#if defined(_WIN32)
        snprintf(cmd, sizeof(cmd), "start \"\" \"%s\"", url);
#elif defined(__APPLE__)
        snprintf(cmd, sizeof(cmd), "open \"%s\"", url);
#else
        snprintf(cmd, sizeof(cmd), "xdg-open \"%s\" >/dev/null 2>&1 &", url);
#endif
        if (open_browser)
        {
            const int ret = system(cmd);
            if (ret != 0)
                fprintf(stderr, "Couldn't open a browser. Open the URL above\n");
        }
    }

    // One request per connection, one connection at a time. Plenty for one local browser tab
    for (;;)
    {
        socket_t client = accept(listener, NULL, NULL);
        if (client == INVALID_SOCKET)
            continue;

        // Only the request line matters: "GET /path HTTP/1.1"
        char req[4096];
        int  req_len = 0;
        {
            while (req_len < (int)sizeof(req) - 1)
            {
                const int got = recv(client, req + req_len, (int)sizeof(req) - 1 - req_len, 0);
                if (got <= 0)
                    break;
                req_len      += got;
                req[req_len]  = 0;
                if (strstr(req, "\r\n\r\n"))
                    break;
            }
            req[req_len] = 0;
        }

        char method[8]    = {0};
        char target[1024] = {0};
        {
            const int fields = sscanf(req, "%7s %1023s", method, target);
            if (fields != 2)
            {
                close_socket(client);
                continue;
            }
        }
        const bool is_head = strcmp(method, "HEAD") == 0;
        if (!is_head && strcmp(method, "GET") != 0)
        {
            send_status(client, "405 Method Not Allowed");
            close_socket(client);
            continue;
        }

        // Decode the path. Drop the query string, decode %XX, and refuse anything that could leave the build folder
        char rel[1024] = {0};
        bool path_ok   = target[0] == '/';
        {
            int out = 0;
            for (const char* c = target + 1; *c && *c != '?' && *c != '#' && out < (int)sizeof(rel) - 1; c++)
            {
                char ch = *c;
                if (ch == '%' && c[1] && c[2])
                {
                    char hex[3]  = {c[1], c[2], 0};
                    ch           = (char)strtol(hex, NULL, 16);
                    c           += 2;
                }
                rel[out++] = ch;
            }
            rel[out] = 0;

            if (out == 0)
                snprintf(rel, sizeof(rel), "%s", WEB_SERVE_PAGE);
            if (strstr(rel, "..") || strchr(rel, '\\') || strchr(rel, ':') || rel[0] == '/')
                path_ok = false;
        }
        if (!path_ok)
        {
            send_status(client, "403 Forbidden");
            close_socket(client);
            continue;
        }

        char path[2048];
        snprintf(path, sizeof(path), "%s/%s", WEB_SERVE_ROOT, rel);
        FILE* f = fopen_utf8(path, "rb");
        if (!f)
        {
            send_status(client, "404 Not Found");
            close_socket(client);
            continue;
        }

        fseek(f, 0, SEEK_END);
        const long size = ftell(f);
        fseek(f, 0, SEEK_SET);

        // .wasm must be application/wasm, or the browser can't stream-compile it
        const char* type = "application/octet-stream";
        {
            const char* ext = strrchr(rel, '.');
            if (ext && strcmp(ext, ".html") == 0)
                type = "text/html; charset=utf-8";
            else if (ext && (strcmp(ext, ".js") == 0 || strcmp(ext, ".mjs") == 0))
                type = "text/javascript; charset=utf-8";
            else if (ext && strcmp(ext, ".wasm") == 0)
                type = "application/wasm";
            else if (ext && strcmp(ext, ".json") == 0)
                type = "application/json";
            else if (ext && strcmp(ext, ".css") == 0)
                type = "text/css";
            else if (ext && strcmp(ext, ".png") == 0)
                type = "image/png";
            else if (ext && strcmp(ext, ".svg") == 0)
                type = "image/svg+xml";
        }

        char      head[512];
        const int head_len = snprintf(
            head,
            sizeof(head),
            "HTTP/1.1 200 OK\r\nContent-Type: %s\r\nContent-Length: %ld\r\nConnection: close\r\n"
            "Cross-Origin-Opener-Policy: same-origin\r\nCross-Origin-Embedder-Policy: require-corp\r\n"
            // Each rebuild should load fresh, not from the cache
            "Cache-Control: no-store\r\n\r\n",
            type,
            size);
        bool ok = send_all(client, head, (size_t)head_len);

        static char buf[1 << 16];
        while (ok && !is_head)
        {
            const size_t n = fread(buf, 1, sizeof(buf), f);
            if (n == 0)
                break;
            ok = send_all(client, buf, n);
        }
        fclose(f);
        // Half-close first: closing outright can reset the connection and drop data not yet sent
        shutdown(client, 1); // SD_SEND / SHUT_WR
        close_socket(client);
    }
}
