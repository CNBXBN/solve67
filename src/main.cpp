// Port of the solve67_gui.c Job / start_job / worker_proc interface.
// UI assets and music are embedded at build time. No remote dependencies.
#include "solver.hpp"
#include "assets.hpp"
#include <random>
#include <sstream>
#include <iomanip>
#include <fstream>
#include <memory>
#include <cstring>
#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock bad = INVALID_SOCKET;
static void closefd(Sock s) {
    closesocket(s);
}
#else
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <sys/select.h>
using Sock = int;
constexpr Sock bad = -1;
static void closefd(Sock s) {
    close(s);
}
#endif

static string json(const string &s) {
    string o = "\"";
    for (unsigned char ch : s) {
        if (ch == '"' || ch == '\\')
            o += '\\';
        if (ch >= 32)
            o += char(ch);
    }
    return o + "\"";
}
static string nonce() {
    random_device rng;
    ostringstream s;
    for (int i = 0; i < 4; i++)
        s << hex << setfill('0') << setw(8) << rng();
    return s.str();
}
static string devices(OpenCL &cl) {
    ostringstream s;
    s << "{\"cpu\":" << workers() << ",\"devices\":[";
    for (size_t i = 0; i < cl.devices.size(); i++)
        s << (i ? "," : "") << json(cl.devices[i].name);
    s << "]}";
    return s.str();
}
struct Job {
    thread worker;
    Status st;
    string digits;
    int device;
    Job(OpenCL &cl, string d, int id, int cap) : digits(std::move(d)), device(id) {
        worker = thread([this, &cl, cap]() { solve(digits, cl, device, st, cap); });
    }
    ~Job() {
        st.stop = true;
        if (worker.joinable())
            worker.join();
    }
    string report(size_t offset) {
        lock_guard<mutex> guard(st.lock);
        ostringstream o;
        o << "{\"done\":" << st.done << ",\"stopped\":" << st.stop << ",\"error\":" << json(st.error)
          << ",\"digits\":" << json(digits) << ",\"device\":" << device << ",\"first\":" << st.first
          << ",\"time\":" << (st.done ? st.total : elapsed(st.start)) << ",\"gpu\":" << st.gpu
          << ",\"tested\":" << st.tested << ",\"cost\":" << st.layer << ",\"list\":[";
        for (size_t i = offset; i < st.answers.size(); ++i)
            o << (i == offset ? "" : ",") << json(st.answers[i]);
        return o.str() + "]}";
    }
};
static void sendall(Sock sock, const string &data) {
    size_t i = 0;
    while (i < data.size()) {
        int n = send(sock, data.c_str() + i, int(data.size() - i), 0);
        if (n <= 0)
            return;
        i += n;
    }
}
static void reply(Sock s, const string &data, int code = 200, bool html = false) {
    string h = "HTTP/1.1 " + to_string(code) + (code == 200 ? " OK" : " Error") + "\r\nContent-Type: ";
    h += html ? "text/html" : "application/json";
    h += "; charset=utf-8\r\nConnection: close\r\nCache-Control: no-store\r\nReferrer-Policy: "
         "no-referrer\r\nX-Frame-Options: DENY\r\nX-Content-Type-Options: "
         "nosniff\r\nContent-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; script-src "
         "'unsafe-inline'; media-src data:; img-src data:; connect-src 'self'; base-uri 'none'; "
         "frame-ancestors 'none'\r\nContent-Length: " +
         to_string(data.size()) + "\r\n\r\n";
    sendall(s, h);
    sendall(s, data);
}
static bool launch(const string &url) {
#ifdef _WIN32
    wstring u(url.begin(), url.end());
    wchar_t pf[1024];
    for (auto var : {L"ProgramFiles(x86)", L"ProgramFiles"}) {
        auto len = GetEnvironmentVariableW(var, pf, 1024);
        if (!len || len >= 1024)
            continue;
        for (auto path : {L"\\Microsoft\\Edge\\Application\\msedge.exe",
                          L"\\Google\\Chrome\\Application\\chrome.exe"}) {
            wstring exe = wstring(pf) + path;
            if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES)
                continue;
            wstring arg =
                L"--app=" + u + L" --window-size=1150,820 --autoplay-policy=no-user-gesture-required";
            if ((intptr_t)ShellExecuteW(nullptr, L"open", exe.c_str(), arg.c_str(), nullptr,
                                        SW_SHOWNORMAL) > 32)
                return true;
        }
    }
    return (intptr_t)ShellExecuteW(nullptr, L"open", u.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32;
#else
    if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY"))
        return false;
    if (fork() == 0) {
        for (auto name : {"google-chrome", "chromium", "chromium-browser", "microsoft-edge"}) {
            string arg = "--app=" + url;
            execlp(name, name, arg.c_str(), "--window-size=1150,820",
                   "--autoplay-policy=no-user-gesture-required", (char *)nullptr);
        }
        execlp("xdg-open", "xdg-open", url.c_str(), (char *)nullptr);
        execlp("firefox", "firefox", url.c_str(), (char *)nullptr);
        _exit(1);
    }
    return true;
#endif
}
static int run(int argc, char **argv) {
    OpenCL cl;
    cl.enumerate();
    string mode = argc > 1 ? argv[1] : "";
    if (mode == "--devices") {
        cout << devices(cl) << endl;
        return 0;
    }
    if (mode == "--solve" && argc >= 3) {
        int d = argc > 3 ? atoi(argv[3]) : -1;
        if (!valid(argv[2]) || d < -1 || d >= int(cl.devices.size()))
            return 2;
        Job j(cl, argv[2], d, 5000);
        j.worker.join();
        cout << j.report(0) << endl;
        return 0;
    }
#ifdef _WIN32
    WSADATA ws;
    if (WSAStartup(MAKEWORD(2, 2), &ws))
        return 1;
#else
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
#endif
    Sock server = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (server == bad || ::bind(server, (sockaddr *)&addr, sizeof(addr)) || ::listen(server, 16))
        return 1;
#ifdef _WIN32
    int len = sizeof(addr);
#else
    socklen_t len = sizeof(addr);
#endif
    if (getsockname(server, (sockaddr *)&addr, &len))
        return 1;
    string host = "127.0.0.1:" + to_string(ntohs(addr.sin_port)), prefix = "/" + nonce() + "/",
           url = "http://" + host + prefix;
    const string ui(html_data, sizeof(html_data) - 1);
    if (mode == "--serve")
        cout << url << endl;
    else {
#ifndef _WIN32
        cout << "67计算软件  " << url << endl;
#endif
        if (!launch(url)) {
#ifdef _WIN32
            wstring msg = L"请在浏览器中打开本机地址\n" + wstring(url.begin(), url.end());
            MessageBoxW(nullptr, msg.c_str(), L"67计算软件", MB_OK);
#endif
        }
    }
    unique_ptr<Job> job;
    auto last = Clock::now();
    bool closing = false;
    while (elapsed(last) < (closing ? 1700 : 180000)) {
        fd_set f;
        FD_ZERO(&f);
        FD_SET(server, &f);
        timeval tv{0, 300000};
        if (select(int(server) + 1, &f, nullptr, nullptr, &tv) <= 0)
            continue;
        Sock s = accept(server, nullptr, nullptr);
        if (s == bad)
            continue;
#ifdef _WIN32
        DWORD timeout = 1000;
#else
        timeval timeout{1, 0};
#endif
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&timeout, sizeof(timeout));
        string req;
        while (req.size() < 8192 && req.find("\r\n\r\n") == string::npos) {
            char b[2048];
            int got = recv(s, b, sizeof(b), 0);
            if (got <= 0)
                break;
            req.append(b, got);
        }
        if (req.empty()) {
            closefd(s);
            continue;
        }
        string method, path, ver;
        istringstream line(req);
        line >> method >> path >> ver;
        if (path.compare(0, prefix.size(), prefix) ||
            req.find("\r\nHost: " + host + "\r\n") == string::npos) {
            reply(s, "{}", 404);
            closefd(s);
            continue;
        }
        path.erase(0, prefix.size());
        last = Clock::now();
        closing = false;
        if (method == "GET" && path.empty())
            reply(s, ui, 200, true);
        else if (method != "POST")
            reply(s, "{}", 405);
        else if (path == "info")
            reply(s, devices(cl));
        else if (path == "alive")
            reply(s, "{}");
        else if (path == "bye") {
            closing = true;
            reply(s, "{}");
        } else if (path == "cancel" && job) {
            if (!job->st.done)
                job->st.stop = true;
            reply(s, "{}");
        } else if (path.rfind("poll/", 0) == 0 && job)
            reply(s, job->report(strtoul(path.c_str() + 5, nullptr, 10)));
        else if (path.rfind("run/", 0) == 0) {
            replace(path.begin(), path.end(), '/', ' ');
            istringstream fields(path);
            string cmd, digits;
            int device, cap;
            if (!(fields >> cmd >> digits >> device >> cap) || !valid(digits) || device < -1 ||
                device >= int(cl.devices.size()) || (cap != 5000 && cap != 25000))
                reply(s, "{}", 400);
            else if (job && !job->st.done)
                reply(s, "{}", 409);
            else {
                job.reset();
                job = make_unique<Job>(cl, digits, device, cap);
                reply(s, "{}");
            }
        } else
            reply(s, "{}", 404);
        closefd(s);
    }
    closefd(server);
    job.reset();
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
int main(int argc, char **argv) {
    try {
        int rc = run(argc, argv);
#ifdef _WIN32
        if (rc == 1)
            MessageBoxW(nullptr, L"本机界面启动失败，请检查本机回环网络是否可用。", L"67计算软件",
                        MB_ICONERROR);
#endif
        return rc;
    } catch (const exception &e) {
        cerr << e.what() << endl;
        return 1;
    }
}
