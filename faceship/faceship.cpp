// faceship.cpp - Faceship, the one-click "bring your own game" builder.
//
// Faceship ships with NO game files. You point it at the disc you extracted from your
// own copy of Super Mario Galaxy 2 (USA, SB4E01) with Dolphin; Faceship checks it,
// makes sure the free build tools are installed, translates the game's program
// (tools/recomp.py), compiles the PC version, and puts galaxy2.exe next to your
// disc files. Nothing it makes from your disc ever leaves your PC.
//
// Build Faceship itself:  clang++ -O2 -static faceship/faceship.cpp -o Faceship.exe -lole32 -lshell32 -lbcrypt -luuid
// Usage:  Faceship.exe                 (asks for the folder)
//         Faceship.exe "D:\SMG2"       (folder given; --yes answers yes to every question, --no-start skips starting the game)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shobjidl.h>
#include <bcrypt.h>
#include <cstdio>
#include <cstdarg>
#include <string>
#include <vector>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

static FILE* g_log = nullptr;
static bool g_yes = false, g_noStart = false;

// ---------------------------------------------------------------- output
static void say(const char* fmt, ...) {
    char buf[4096];
    va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    std::fputs(buf, stdout); std::fflush(stdout);
    if (g_log) { std::fputs(buf, g_log); std::fflush(g_log); }
}
static void color(int c) { SetConsoleTextAttribute(GetStdHandle(STD_OUTPUT_HANDLE), (WORD)c); }
static void step(int n, int total, const char* what) {
    color(14); say("\n[%d/%d] %s\n", n, total, what); color(7);
}
static void fail(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    color(12); say("\nProblem: %s\n", buf); color(7);
    say("\nA full record of this run is in faceship.log next to Faceship.exe.\nPress Enter to close.");
    std::getchar();
    std::exit(1);
}
static bool ask(const char* q) {
    if (g_yes) { say("%s [Y/n] y (--yes)\n", q); return true; }
    say("%s [Y/n] ", q);
    char line[64] = {};
    if (!std::fgets(line, sizeof line, stdin)) return false;
    if (g_log) std::fprintf(g_log, "%s", line);
    return line[0] != 'n' && line[0] != 'N';
}

// ---------------------------------------------------------------- strings
static std::wstring W(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n); return w;
}
static std::string U(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0'); WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr); return s;
}
static std::string quote(const fs::path& p) { return "\"" + U(p.wstring()) + "\""; }

// ---------------------------------------------------------------- the disc
static const uint64_t kDolSize = 7546080;
static const char* kDolSha1 = "7d79810889824edd01c4ff02624713060a69818c";   // USA, SB4E01, revision 0

static std::string sha1_file(const fs::path& p) {
    BCRYPT_ALG_HANDLE alg = nullptr; BCRYPT_HASH_HANDLE h = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA1_ALGORITHM, nullptr, 0) != 0) return "";
    BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0);
    std::ifstream f(p, std::ios::binary);
    std::vector<char> buf(1 << 20);
    while (f) { f.read(buf.data(), buf.size()); if (f.gcount()) BCryptHashData(h, (PUCHAR)buf.data(), (ULONG)f.gcount(), 0); }
    unsigned char out[20]; BCryptFinishHash(h, out, 20, 0);
    BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0);
    char hex[41]; for (int i = 0; i < 20; i++) std::snprintf(hex + 2 * i, 3, "%02x", out[i]);
    return hex;
}

// The folder Dolphin made ("Extract Entire Disc"), or its sys folder, or a folder above it.
static fs::path find_dol(const fs::path& root) {
    for (const char* rel : {"sys/main.dol", "main.dol", "DATA/sys/main.dol", "P-SB4E/sys/main.dol"}) {
        std::error_code ec;
        if (fs::exists(root / rel, ec)) return root / rel;
    }
    std::error_code ec;   // one level down (e.g. the user picked the folder that holds the extracted folder)
    for (auto& d : fs::directory_iterator(root, ec))
        if (d.is_directory(ec))
            for (const char* rel : {"sys/main.dol", "DATA/sys/main.dol"})
                if (fs::exists(d.path() / rel, ec)) return d.path() / rel;
    return {};
}

static fs::path pick_folder() {
    fs::path result;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        DWORD opts = 0; dlg->GetOptions(&opts); dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Faceship: choose the folder you extracted your Super Mario Galaxy 2 disc to");
        if (SUCCEEDED(dlg->Show(GetConsoleWindow()))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(dlg->GetResult(&item))) {
                PWSTR p = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) { result = p; CoTaskMemFree(p); }
                item->Release();
            }
        }
        dlg->Release();
    }
    return result;
}

// ---------------------------------------------------------------- tools
static std::wstring reg_path(HKEY root, const wchar_t* key) {
    wchar_t buf[32768]; DWORD sz = sizeof buf;
    if (RegGetValueW(root, key, L"Path", RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return L"";
    wchar_t exp[32768]; ExpandEnvironmentStringsW(buf, exp, 32768); return exp;
}
// PATH as Windows has it now (so tools installed a moment ago are found), plus winget's folders.
static void refresh_path() {
    std::wstring p = reg_path(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment") + L";" +
                     reg_path(HKEY_CURRENT_USER, L"Environment");
    wchar_t local[MAX_PATH]; GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    fs::path winget = fs::path(local) / "Microsoft" / "WinGet";
    p += L";" + (winget / "Links").wstring();
    std::error_code ec;
    for (auto& d : fs::directory_iterator(winget / "Packages", ec)) {   // llvm-mingw, ninja ... unpacked by winget
        for (auto& e : fs::directory_iterator(d.path(), ec)) {
            if (fs::exists(e.path() / "bin" / "clang++.exe", ec)) p += L";" + (e.path() / "bin").wstring();
        }
        if (fs::exists(d.path() / "ninja.exe", ec)) p += L";" + d.path().wstring();
    }
    for (const wchar_t* extra : {L"C:\\llvm-mingw\\bin", L"C:\\Program Files\\CMake\\bin", L"C:\\Program Files\\Git\\cmd"})
        p += std::wstring(L";") + extra;
    SetEnvironmentVariableW(L"PATH", p.c_str());
}
static fs::path find_tool(const wchar_t* exe) {
    wchar_t buf[MAX_PATH];
    wchar_t path[32768]; GetEnvironmentVariableW(L"PATH", path, 32768);
    std::wstring all = path; size_t a = 0;
    while (a <= all.size()) {
        size_t b = all.find(L';', a); if (b == std::wstring::npos) b = all.size();
        std::wstring dir = all.substr(a, b - a); a = b + 1;
        if (dir.empty() || dir.find(L"WindowsApps") != std::wstring::npos) continue;   // skip the Store's python stub
        if (SearchPathW(dir.c_str(), exe, nullptr, MAX_PATH, buf, nullptr)) return buf;
    }
    return {};
}

static int run(const std::string& cmd, const fs::path& cwd) {
    say("> %s\n", cmd.c_str());
    STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi{};
    std::wstring c = W(cmd);
    if (!CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, 0, nullptr, cwd.wstring().c_str(), &si, &pi)) return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return (int)code;
}

struct Tool { const wchar_t* exe; const char* name; const char* winget; fs::path path; };

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleW(L"Faceship - build Super Mario Galaxy 2 for PC from your own disc");
    wchar_t me[MAX_PATH]; GetModuleFileNameW(nullptr, me, MAX_PATH);
    fs::path home = fs::path(me).parent_path();          // the unzipped Faceship folder (the source code)
    g_log = _wfopen((home / "faceship.log").wstring().c_str(), L"w");
    fs::path pickedArg;
    for (int i = 1; i < argc; i++) { std::string a = argv[i]; if (a == "--yes") g_yes = true; else if (a == "--no-start") g_noStart = true; else pickedArg = fs::path(W(a)); }

    color(11);
    say("  ___                 _    _\n"
        " | __|_ _ __ ___ _____| |_ (_)_ __\n"
        " | _/ _` / _/ -_|_-<_-< ' \\| | '_ \\\n"
        " |_|\\__,_\\__\\___/__/__/_||_|_| .__/\n"
        "                             |_|\n");
    color(7);
    say("\nFaceship builds the PC version of Super Mario Galaxy 2 from YOUR OWN disc.\n"
        "No game files come with Faceship: bring your own game.\n\n"
        "You need: the USA disc (SB4E01) extracted with Dolphin\n"
        "(right-click the game > Properties > Filesystem > right-click the disc > Extract Entire Disc).\n");

    if (!fs::exists(home / "tools" / "recomp.py") || !fs::exists(home / "CMakeLists.txt"))
        fail("Faceship.exe must stay in the folder it was unzipped with (next to tools, runtime and CMakeLists.txt).");
    const int total = 6;

    // 1. the disc
    step(1, total, "Find your extracted disc");
    fs::path picked = pickedArg;
    if (picked.empty()) { say("A folder picker is opening...\n"); picked = pick_folder(); }
    if (picked.empty()) fail("No folder was chosen.");
    fs::path dol = find_dol(picked);
    if (dol.empty()) fail("There is no sys\\main.dol in %s. Choose the folder Dolphin extracted the disc to.", U(picked.wstring()).c_str());
    say("Found %s\n", U(dol.wstring()).c_str());

    // 2. right version?
    step(2, total, "Check it is the right game version");
    {
        std::error_code ec;
        uint64_t size = fs::file_size(dol, ec);
        std::string id;
        if (FILE* b = _wfopen((dol.parent_path() / "boot.bin").wstring().c_str(), L"rb")) { char g[7] = {}; std::fread(g, 1, 6, b); std::fclose(b); id = g; }
        std::string sha = sha1_file(dol);
        say("Game ID %s, main.dol %llu bytes, SHA-1 %s\n", id.empty() ? "(boot.bin not found)" : id.c_str(), (unsigned long long)size, sha.c_str());
        if (sha != kDolSha1) {
            if (!id.empty() && id != "SB4E01") fail("This is %s. Faceship only supports the USA version, SB4E01.", id.c_str());
            fail("This main.dol is not the USA SB4E01 revision 0 that Faceship supports (different contents). "
                 "Extract the disc again with Dolphin, or check you have the USA version.");
        }
        say("Correct: Super Mario Galaxy 2, USA, revision 0.\n");
    }

    // 3. build tools
    step(3, total, "Check the free build tools");
    refresh_path();
    std::vector<Tool> tools = {
        {L"python.exe", "Python", "Python.Python.3.13", {}},
        {L"cmake.exe", "CMake", "Kitware.CMake", {}},
        {L"ninja.exe", "Ninja", "Ninja-build.Ninja", {}},
        {L"clang++.exe", "llvm-mingw (C++ compiler)", "MartinStorsjo.LLVM-MinGW.UCRT", {}},
        {L"git.exe", "Git", "Git.Git", {}},
    };
    std::vector<Tool*> missing;
    for (Tool& t : tools) {
        t.path = find_tool(t.exe);
        if (t.path.empty()) { missing.push_back(&t); say("  missing: %s\n", t.name); }
        else say("  found:   %-28s %s\n", t.name, U(t.path.wstring()).c_str());
    }
    if (!missing.empty()) {
        say("\nFaceship can install the missing tools with winget (Windows' own app installer).\n"
            "They are free; winget shows each one's licence, and answering Y accepts them.\n");
        if (!ask("Install the missing tools now?")) fail("The build tools are needed. See GUIDE.md section 3 to install them by hand.");
        for (Tool* t : missing)
            run(std::string("winget install --id ") + t->winget + " -e --source winget --accept-package-agreements --accept-source-agreements", home);
        refresh_path();
        for (Tool* t : missing) {
            t->path = find_tool(t->exe);
            if (t->path.empty()) fail("%s still cannot be found. Close Faceship, open it again (Windows may need a moment), or install it by hand (GUIDE.md section 3).", t->name);
            say("  found:   %-28s %s\n", t->name, U(t->path.wstring()).c_str());
        }
    }
    auto P = [&](int i) { return tools[i].path; };
    fs::path clangxx = P(3), clang = P(3).parent_path() / "clang.exe";

    // 4. translate
    step(4, total, "Translate the game's program to C++ (about a minute)");
    if (run(quote(P(0)) + " " + quote(home / "tools" / "recomp.py") + " " + quote(dol) + " generated/SB4E01", home) != 0)
        fail("The translator stopped with an error (see above).");

    // 5. compile
    step(5, total, "Compile the PC version (10-30 minutes the first time; later runs are quicker)");
    if (run(quote(P(1)) + " -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=" + quote(clangxx) +
            " -DCMAKE_C_COMPILER=" + quote(clang) + " -DCMAKE_MAKE_PROGRAM=" + quote(P(2)), home) != 0)
        fail("Setting up the build failed (see above). The first build downloads SDL3 from GitHub, so it needs the internet.");
    if (run(quote(P(2)) + " -C build galaxy2", home) != 0) fail("Compiling failed (see above).");

    // 6. install next to the disc
    step(6, total, "Put the game next to your disc files");
    fs::path sys = dol.parent_path(), exe = sys / "galaxy2.exe";
    std::error_code ec;
    fs::copy_file(home / "build" / "galaxy2.exe", exe, fs::copy_options::overwrite_existing, ec);
    if (ec) fail("Could not copy galaxy2.exe to %s (%s). Is the game still running?", U(sys.wstring()).c_str(), ec.message().c_str());
    {
        std::ofstream bat(sys / "Play Galaxy 2.bat");
        bat << "@echo off\r\nrem Made by Faceship. Starts the PC version with sound on; messages go to galaxy2.log.\r\n"
               "cd /d \"%~dp0\"\r\ngalaxy2.exe --audio 2> galaxy2.log\r\n";
    }
    color(10);
    say("\nDone! Your game is in:\n  %s\nStart it with \"Play Galaxy 2.bat\" in that folder (or double-click galaxy2.exe).\n"
        "In the game, press both sticks in (L3 + R3) or F1 for the PC menu.\n", U(sys.wstring()).c_str());
    color(7);
    if (!g_noStart && ask("\nStart the game now?")) {
        STARTUPINFOW si{}; si.cb = sizeof si; PROCESS_INFORMATION pi{};
        std::wstring c = L"\"" + exe.wstring() + L"\" --audio";
        if (CreateProcessW(nullptr, &c[0], nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, sys.wstring().c_str(), &si, &pi)) {
            CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        }
    }
    if (g_log) std::fclose(g_log);
    return 0;
}
