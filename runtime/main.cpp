// main.cpp - starts the translated game.
//
// Milestone 1: loads main.dol into memory, sets up the CPU the way the Wii's
// boot code would, and calls the game's entry point. Without graphics, disc and
// controller support yet, it stops as soon as the game touches real hardware.
#include "menu.h"
#include "ppc.h"
#include "func_table.h"
#include "dol_layout.h"
#include "boot.h"
#include "fiber.h"
#include "disc.h"
#include "window.h"
#include <string>
#include <cstdio>
#include <cstdlib>
#include <vector>

void f_80004050(Ctx*);   // __start, the game's entry point

int gx_selftest();
int interp_selftest();

#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned int __stdcall timeBeginPeriod(unsigned int);
#endif
int main(int argc, char** argv) {
#ifdef _WIN32
    timeBeginPeriod(1);   // 1 ms timer precision: short waits must not round up to 16 ms
#endif
    settings_load_and_apply_env();   // galaxy2_settings.ini (the PC menu's settings)
    if (argc >= 2 && std::string(argv[1]) == "--gx-selftest") {
        g_phys = (uint8_t*)std::calloc(1, 0x20000000);
        if (argc >= 3 && std::string(argv[2]) == "--gpu") {   // same pictures, drawn by the graphics chip
            bool gx_gpu_start_headless(); void gpu_set_readback(bool);
            if (!gx_gpu_start_headless()) { std::printf("graphics-chip renderer could not start\n"); return 1; }
            gpu_set_readback(true);
        }
        return gx_selftest();
    }
    bool interpTest = argc >= 3 && std::string(argv[1]) == "--interp-selftest";
    if (interpTest) { argv++; argc--; }
    // "--audio": sound on at full volume, whatever mute settings say
    std::vector<char*> args(argv, argv + argc);
    for (size_t i = 1; i < args.size();) {
        if (std::string(args[i]) == "--audio") {
#ifdef _WIN32
            _putenv_s("G2_FORCE_AUDIO", "1");
#else
            setenv("G2_FORCE_AUDIO", "1", 1);
#endif
            args.erase(args.begin() + i);
        } else i++;
    }
    // No main.dol given (e.g. galaxy2.exe was double-clicked): look next to the program.
    static std::string found;
    if (args.size() < 2) {
        std::string dir = menu_exe_dir();
        for (const char* rel : {"main.dol", "sys/main.dol", "../sys/main.dol", "smg2/sys/main.dol"}) {
            std::string p = dir + rel;
            if (FILE* t = std::fopen(p.c_str(), "rb")) { std::fclose(t); found = p; break; }
        }
        if (found.empty()) {
            std::printf("Usage: galaxy2 <path to main.dol> [--audio]\n(or put galaxy2.exe next to main.dol and double-click it)\n");
            return 1;
        }
        args.push_back(&found[0]);
        std::printf("Using %s\n", found.c_str());
    }
    argc = (int)args.size(); args.push_back(nullptr); argv = args.data();
    FILE* fp = std::fopen(argv[1], "rb");
    if (!fp) { std::printf("Could not open %s\n", argv[1]); return 1; }
    std::vector<uint8_t> dol;
    uint8_t buf[65536]; size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, fp)) > 0) dol.insert(dol.end(), buf, buf + n);
    std::fclose(fp);

    g_phys = (uint8_t*)std::calloc(1, 0x20000000);   // 512 MB physical address space
    if (!g_phys) { std::printf("Not enough memory\n"); return 1; }
    // Clear the zero-initialised area FIRST: on Wii discs it overlaps the small
    // data sections, which must then be copied in on top of it.
    std::memset(M(kBssAddr), 0, kBssSize);
    for (const DolSection& s : kDolSections)
        std::memcpy(M(s.addr), dol.data() + s.fileOffset, s.size);
    if (interpTest) return interp_selftest();

    // boot.bin sits next to main.dol in the folder Dolphin extracted.
    std::string bootPath = argv[1];
    size_t slash = bootPath.find_last_of("/\\");
    bootPath = (slash == std::string::npos ? std::string() : bootPath.substr(0, slash + 1)) + "boot.bin";
    uint8_t header[0x20] = {};
    bool haveHeader = false;
    if (FILE* hb = std::fopen(bootPath.c_str(), "rb")) {
        haveHeader = std::fread(header, 1, sizeof header, hb) == sizeof header;
        std::fclose(hb);
    }
    if (!haveHeader) std::printf("Note: boot.bin not found next to main.dol; game ID left blank.\n");
    setup_low_memory(haveHeader ? header : nullptr);

    // The virtual disc: the rest of the extracted game folder next to sys/.
    std::string sysFolder = bootPath.substr(0, bootPath.size() - 8);   // ".../sys/"
    if (disc_open(sysFolder)) {
        // Like the apploader, put the disc's file table at the top of MEM1 and
        // tell the OS where it is (0x80000038) - free memory ends just below it.
        const std::vector<uint8_t>& fst = disc_fst();
        uint32_t fstAddr = (0x817FEC60u - (uint32_t)fst.size()) & ~31u;
        std::memcpy(M(fstAddr), fst.data(), fst.size());
        st32(0x80000038, fstAddr);
        st32(0x8000003C, (uint32_t)fst.size());
        st32(0x80000034, fstAddr);
    }

    window_init();

    static Ctx ctx = {};
    ctx.r[1] = 0x816FFFF0;   // initial stack pointer, like the Wii's apploader leaves it
    ctx.msr  = 0x00002032;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("Loaded main.dol, %u translated functions. Jumping to entry point 0x%08X...\n",
                g_funcCount, kEntry);
    // The game runs on a fiber with a big stack, so it can switch between its threads.
    fiber_run_main([](void* p) {
        f_80004050((Ctx*)p);
        std::printf("Entry point returned.\n");
        std::exit(0);
    }, &ctx, 16u << 20);
    return 0;
}
