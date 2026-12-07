#include "PCH.h"
#include "RagdollFilterFix.h"

#include <Windows.h>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>

using namespace std::literals;
namespace logger = SKSE::log;

// =====================================================================================
//  MaxCarnageNullGuard v2 — version-independent null-crash recovery for maximum-carnage.dll
//
//  Background:
//    Maximum Carnage's death effects (Bisection, the bear/creature copy, etc.) read fields
//    off actor 3D / NiAVObject nodes. When a required node is null at the moment a kill's
//    gore effect fires, the effect dereferences a null pointer and crashes to desktop.
//    Example: BisectionH -> NiAVObject::Flag::reset on a null node -> "mov ecx,[rcx]" with
//    rcx ~ 0xF4 (null node + flags offset). The bad address is always near-null.
//
//  This guard:
//    Installs a vectored exception handler. On a NULL-pointer access violation whose
//    faulting instruction is inside maximum-carnage.dll, it walks the stack (using the
//    DLL's own unwind tables) up to the first return address OUTSIDE maximum-carnage.dll
//    -- i.e. where the game / hit-hook chain called in -- and resumes execution there.
//    Net effect: that single hit's Maximum Carnage effect is aborted (no gore that time),
//    the game keeps running, no CTD.
//
//  Why it is version-independent:
//    It uses NO hardcoded offsets and NO byte patterns. It only checks "did a null deref
//    happen inside this module?" and unwinds using the module's own .pdata tables, which
//    the compiler regenerates every build. When Maximum Carnage is recompiled and its
//    internal layout shifts, this guard keeps working unchanged -- it catches null
//    derefs anywhere in the DLL, not at specific addresses.
//
//  Safety:
//    - Acts ONLY on access violations whose fault address is below kNullThreshold (a null
//      pointer plus a small struct offset) AND whose faulting instruction is in
//      maximum-carnage.dll's .text. Everything else passes straight through, so
//      CrashLoggerSSE still catches genuine, unrelated crashes.
//    - If a clean unwind target cannot be found, or anything looks off, it does NOTHING
//      and lets the original crash proceed exactly as before. It can never make a crash
//      worse than the status quo.
//    - Trade-off: aborting the effect skips the C++ destructors of the unwound Maximum
//      Carnage frames. In practice those frames hold only small transient locals, and a
//      recovery only happens on what would otherwise have been a hard CTD, so the cost is
//      a tiny, rare leak in exchange for not crashing.
// =====================================================================================

namespace MaxCarnageNullGuard
{
    static constexpr uintptr_t kNullThreshold   = 0x10000;  // fault addr below this == null+offset
    static constexpr uint32_t  kLogFirstN       = 50;
    static constexpr uint32_t  kLogEveryN       = 200;
    static constexpr int       kMaxUnwindFrames = 64;
    static constexpr uintptr_t kMaxStackWalk    = 0x200000; // 2 MB sanity bound on target frame

    static uintptr_t             s_modBase   = 0;
    static uintptr_t             s_modEnd    = 0;  // base + SizeOfImage
    static uintptr_t             s_textStart = 0;
    static uintptr_t             s_textEnd   = 0;
    static std::atomic<uint32_t> s_hits{ 0 };
    static PVOID                 s_veh = nullptr;

    static inline bool InModule(uintptr_t a) { return a >= s_modBase && a < s_modEnd; }
    static inline bool InText(uintptr_t a)   { return a >= s_textStart && a < s_textEnd; }

    static bool GetRanges(HMODULE a_mod)
    {
        auto base = reinterpret_cast<uintptr_t>(a_mod);
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
            return false;
        }
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) {
            return false;
        }
        s_modBase = base;
        s_modEnd  = base + nt->OptionalHeader.SizeOfImage;
        auto* sec = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if (std::memcmp(sec[i].Name, ".text", 5) == 0) {
                s_textStart = base + sec[i].VirtualAddress;
                s_textEnd   = s_textStart + sec[i].Misc.VirtualSize;
                return true;
            }
        }
        return false;
    }

    // Virtually unwind a copy of the fault context until the return address leaves
    // maximum-carnage.dll. Fills 'out' with a resumable machine state for that caller.
    static bool ComputeResumeContext(const CONTEXT* a_fault, CONTEXT& a_out)
    {
        CONTEXT ctx = *a_fault;
        UNWIND_HISTORY_TABLE hist{};

        for (int i = 0; i < kMaxUnwindFrames; ++i) {
            DWORD64           imageBase = 0;
            PRUNTIME_FUNCTION fn        = RtlLookupFunctionEntry(ctx.Rip, &imageBase, &hist);
            if (!fn) {
                // No unwind info for this frame -> cannot unwind safely. Bail.
                return false;
            }

            PVOID   handlerData = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx,
                &handlerData, &establisher, nullptr);

            if (ctx.Rip == 0) {
                return false;
            }
            if (!InModule(ctx.Rip)) {
                // ctx now describes the first non-MC caller frame: resume there.
                ctx.Rax = 0;  // benign return value for the aborted (void) effect call
                a_out   = ctx;
                return true;
            }
        }
        return false;
    }

    static LONG NTAPI Handler(EXCEPTION_POINTERS* a_info)
    {
        const auto* er = a_info->ExceptionRecord;

        if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        // ExceptionInformation[0]: 0 read, 1 write, 8 DEP. Recover reads and writes, not DEP.
        if (er->NumberParameters >= 1 && er->ExceptionInformation[0] == 8) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const uintptr_t faultAddr =
            (er->NumberParameters >= 2) ? static_cast<uintptr_t>(er->ExceptionInformation[1]) : ~uintptr_t{ 0 };
        if (faultAddr >= kNullThreshold) {
            return EXCEPTION_CONTINUE_SEARCH;  // only null-ish derefs
        }

        const auto rip = reinterpret_cast<uintptr_t>(er->ExceptionAddress);
        if (!InText(rip)) {
            return EXCEPTION_CONTINUE_SEARCH;  // only crashes originating in maximum-carnage.dll
        }

        CONTEXT resume{};
        if (!ComputeResumeContext(a_info->ContextRecord, resume)) {
            return EXCEPTION_CONTINUE_SEARCH;  // can't recover cleanly -> let it crash as before
        }

        // Sanity: the target frame must be further up the stack, within a sane window.
        const uintptr_t curSp = a_info->ContextRecord->Rsp;
        if (resume.Rsp <= curSp || resume.Rsp > curSp + kMaxStackWalk || resume.Rip == 0) {
            return EXCEPTION_CONTINUE_SEARCH;
        }

        const uint32_t hit = s_hits.fetch_add(1, std::memory_order_relaxed) + 1;
        if (hit <= kLogFirstN || (hit % kLogEveryN) == 0) {
            logger::warn(
                "MaxCarnageNullGuard: recovered null crash @ maximum-carnage.dll+{:X} "
                "(bad addr 0x{:X}) -> resumed at 0x{:X} [hit #{}]",
                rip - s_modBase, faultAddr, resume.Rip, hit);
        }

        // Resume in the first non-MC caller as if the death effect returned. The aborted
        // frames' destructors are skipped (documented trade-off); this only fires on what
        // would otherwise be a CTD.
        *a_info->ContextRecord = resume;
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    static void Install()
    {
        auto* hMod = GetModuleHandleA("maximum-carnage.dll");
        if (!hMod) {
            logger::error("MaxCarnageNullGuard: maximum-carnage.dll not loaded - guard NOT installed.");
            return;
        }
        if (!GetRanges(hMod)) {
            logger::error("MaxCarnageNullGuard: failed to read maximum-carnage.dll headers - guard NOT installed.");
            return;
        }
        logger::info("MaxCarnageNullGuard: maximum-carnage.dll base 0x{:016X}, image end 0x{:016X}, .text 0x{:016X}-0x{:016X}",
            s_modBase, s_modEnd, s_textStart, s_textEnd);

        s_veh = AddVectoredExceptionHandler(1, Handler);
        if (!s_veh) {
            logger::error("MaxCarnageNullGuard: AddVectoredExceptionHandler failed - guard NOT installed.");
            return;
        }
        logger::info("MaxCarnageNullGuard: vectored handler installed - null crashes in maximum-carnage.dll will be recovered.");
    }
}

void SetupLog()
{
    auto logsFolder = SKSE::log::log_directory();
    if (!logsFolder) {
        return;
    }
    auto logPath = *logsFolder / "MaxCarnageNullGuard.log";
    auto sink    = std::make_shared<spdlog::sinks::basic_file_sink_mt>(logPath.string(), true);
    auto log     = std::make_shared<spdlog::logger>("Global", std::move(sink));
    log->set_level(spdlog::level::info);
    log->flush_on(spdlog::level::info);
    spdlog::set_default_logger(std::move(log));
}

// -------------------------------------------------------------------------------------
//  v2: start without the Address Library when it can't be loaded
//
//  SKSE::Init() always loads the Address Library and stops the game with
//  "failed to open address library file" when it can't. This CommonLib build only calls
//  a game "AE" when its minor version is 6 (REL/Module.h, load_version: switch on
//  _version[1]), so on Skyrim 1.7.x it looks for the SE-style version-<ver>.bin, which
//  does not exist. Players missing the Address Library for their game hit the same stop.
//
//  v2 checks first, the same way SKSE::Init would load it. If it will load cleanly,
//  everything runs exactly as v1.1. If not, SKSE::Init is skipped: the null guard and the
//  limb filter fix still run; only the physics re-commit (Address Library ID 77794) is off.
// -------------------------------------------------------------------------------------
namespace AddressLibraryCheck
{
    // Same layout as SKSE's own SKSEInterface (CommonLib's LoadInterface is a view over it).
    struct RawSKSEInterface
    {
        std::uint32_t skseVersion;
        std::uint32_t runtimeVersion;
        std::uint32_t editorVersion;
        std::uint32_t isEditor;
        void* (*QueryInterface)(std::uint32_t);
        std::uint32_t (*GetPluginHandle)();
        std::uint32_t (*GetReleaseIndex)();
        const void* (*GetPluginInfo)(const char*);
    };

    struct RawMessagingInterface
    {
        std::uint32_t interfaceVersion;
        bool (*RegisterListener)(std::uint32_t, const char*, void*);
        bool (*Dispatch)(std::uint32_t, std::uint32_t, void*, std::uint32_t, const char*);
        void* (*GetEventDispatcher)(std::uint32_t);
    };

    constexpr std::uint32_t kMessagingInterfaceID = 5;  // SKSE::LoadInterface::kMessaging

    // True when SKSE::Init will load the Address Library without stopping the game, and the
    // game version CommonLib read from SkyrimSE.exe is the one SKSE reports.
    bool Ready(const RawSKSEInterface* a_skse, std::string& a_why)
    {
        const auto ver = REL::Module::get().version();

        if (ver.pack() != a_skse->runtimeVersion) {
            a_why = std::format("game version read from the exe ({}) is not the one SKSE reports ({}.{}.{})",
                ver.string("."), (a_skse->runtimeVersion >> 24) & 0xFF, (a_skse->runtimeVersion >> 16) & 0xFF,
                (a_skse->runtimeVersion >> 4) & 0xFFF);
            return false;
        }

        if (REL::Module::IsVR()) {
            const auto csv = std::format("Data/SKSE/Plugins/version-{}.csv", ver.string());
            if (!std::filesystem::exists(csv)) {
                a_why = std::format("{} not found", csv);
                return false;
            }
            return true;
        }

        const bool         ae       = REL::Module::IsAE();
        const auto         filename = ae ? std::format("Data/SKSE/Plugins/versionlib-{}.bin", ver.string()) :
                                           std::format("Data/SKSE/Plugins/version-{}.bin", ver.string());
        const std::int32_t wantFormat = ae ? 2 : 1;

        std::ifstream in(filename, std::ios::in | std::ios::binary);
        if (!in.is_open()) {
            a_why = std::format("{} not found", filename);
            return false;
        }
        std::int32_t format = 0;
        std::int32_t fileVer[4]{};
        in.read(reinterpret_cast<char*>(&format), sizeof(format));
        in.read(reinterpret_cast<char*>(fileVer), sizeof(fileVer));
        if (!in) {
            a_why = std::format("{} is too short to read", filename);
            return false;
        }
        if (format != wantFormat) {
            a_why = std::format("{} has format {}, expected {}", filename, format, wantFormat);
            return false;
        }
        for (std::size_t i = 0; i < 4; ++i) {
            if (static_cast<std::uint16_t>(fileVer[i]) != ver[i]) {
                a_why = std::format("{} is for game version {}.{}.{}.{}", filename, fileVer[0], fileVer[1], fileVer[2], fileVer[3]);
                return false;
            }
        }
        return true;
    }
}

static bool s_addressLibrary = false;

static void OnSKSEMessage(SKSE::MessagingInterface::Message* a_msg)
{
    if (a_msg && a_msg->type == SKSE::MessagingInterface::kPostLoad) {
        MaxCarnageNullGuard::Install();
        RagdollFilterFix::Install(s_addressLibrary);  // v1.1: cut limbs keep their ragdoll's collision group
    }
}

SKSEPluginInfo(
    .Version = REL::Version{ 2, 0, 0, 0 },
    .Name = "MaxCarnageNullGuard"sv,
    .Author = ""sv,
    .StructCompatibility = SKSE::StructCompatibility::Independent,
    .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SetupLog();

    logger::info("MaxCarnageNullGuard v2 loading");

    const auto* raw = reinterpret_cast<const AddressLibraryCheck::RawSKSEInterface*>(a_skse);

    std::string why;
    s_addressLibrary = AddressLibraryCheck::Ready(raw, why);

    if (s_addressLibrary) {
        SKSE::Init(a_skse);  // same as v1.1
        logger::info("MaxCarnageNullGuard: Address Library loaded - full mode (same as v1.1)");

        auto* messaging = SKSE::GetMessagingInterface();
        if (messaging && messaging->RegisterListener(OnSKSEMessage)) {
            logger::info("MaxCarnageNullGuard: registered, waiting for kPostLoad");
            return true;
        }
    } else {
        logger::warn("MaxCarnageNullGuard: Address Library not usable ({}) - started without it. "
                     "Null guard and limb filter fix are active; only the limb physics re-commit is off.",
            why);

        auto* messaging = raw->QueryInterface ?
            static_cast<AddressLibraryCheck::RawMessagingInterface*>(raw->QueryInterface(AddressLibraryCheck::kMessagingInterfaceID)) :
            nullptr;
        const std::uint32_t handle = raw->GetPluginHandle ? raw->GetPluginHandle() : 0;
        if (messaging && messaging->RegisterListener &&
            messaging->RegisterListener(handle, "SKSE", reinterpret_cast<void*>(&OnSKSEMessage))) {
            logger::info("MaxCarnageNullGuard: registered, waiting for kPostLoad");
            return true;
        }
    }

    logger::warn("MaxCarnageNullGuard: messaging unavailable, installing immediately");
    MaxCarnageNullGuard::Install();
    RagdollFilterFix::Install(s_addressLibrary);
    return true;
}
