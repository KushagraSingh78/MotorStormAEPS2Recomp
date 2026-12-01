#include "ps2_tracy.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <psapi.h>
#include <mmsystem.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    std::thread g_samplerThread;
    std::atomic<bool> *g_samplerStopPtr = nullptr;

#ifdef _WIN32
    int envIntOr(const char *name, int fallback)
    {
        const char *v = std::getenv(name);
        if (!v || !*v)
            return fallback;
        const int parsed = std::atoi(v);
        return parsed > 0 ? parsed : fallback;
    }

    const char *classifySymbol(const std::string &sym, bool inMainModule, uintptr_t rip)
    {
        if (!inMainModule)
        {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<LPCVOID>(rip), &mbi, sizeof(mbi)) && mbi.Type == MEM_PRIVATE)
                return "JIT/DynamicCode";
            return "OS/ExternalDLL";
        }
        if (sym.rfind("sub_", 0) == 0 || sym.rfind("entry_", 0) == 0 || sym.rfind("func_", 0) == 0)
            return "LiftedEE";
        if (sym.find("ps2_f") != std::string::npos || sym.find("ps2_v") != std::string::npos ||
            sym.find("Ps2Fast") != std::string::npos || sym.find("Ps2IsSpecial") != std::string::npos)
            return "Macro/FPU/FastMem";
        if (sym.find("VU1Interpreter") != std::string::npos || sym.find("Vu1") != std::string::npos)
            return "VU_Interp/JIT";
        if (sym.find("GS::") != std::string::npos || sym.find("glTry") != std::string::npos)
            return "GS_Frontend";
        if (sym.find("PS2Memory::") != std::string::npos || sym.find("VIF") != std::string::npos)
            return "DMA/VIF1/Mem";
        if (sym.find("EeScheduler") != std::string::npos || sym.find("PS2Runtime") != std::string::npos)
            return "Runtime/Scheduler";
        return "OtherMainModule";
    }

    void runSampler(std::atomic<bool> &stopFlag)
    {
        const int startSec = envIntOr("MSAE_EE_SAMPLE_START_SEC", 44);
        const int durSec = envIntOr("MSAE_EE_SAMPLE_DUR_SEC", 16);
        const auto bootTime = std::chrono::steady_clock::now();

        while (!stopFlag.load(std::memory_order_relaxed))
        {
            const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - bootTime).count();
            if (elapsed >= static_cast<double>(startSec) && ps2GetGameThreadWin32Id() != 0u)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        const uint32_t tid = ps2GetGameThreadWin32Id();
        if (tid == 0u || stopFlag.load(std::memory_order_relaxed))
            return;

        HANDLE hThread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
        if (!hThread)
        {
            std::fprintf(stderr, "[ee-sample] OpenThread(%u) failed: %lu\n", tid, GetLastError());
            std::fflush(stderr);
            return;
        }

        std::vector<uintptr_t> samples;
        samples.reserve(static_cast<size_t>(durSec) * 2048u);

        timeBeginPeriod(1);
        const auto sampleStart = std::chrono::steady_clock::now();
        while (!stopFlag.load(std::memory_order_relaxed))
        {
            const double dt = std::chrono::duration<double>(std::chrono::steady_clock::now() - sampleStart).count();
            if (dt >= static_cast<double>(durSec))
                break;

            if (SuspendThread(hThread) != static_cast<DWORD>(-1))
            {
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                const BOOL ok = GetThreadContext(hThread, &ctx);
                ResumeThread(hThread);
                if (ok)
                    samples.push_back(static_cast<uintptr_t>(ctx.Rip));
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
        timeEndPeriod(1);
        CloseHandle(hThread);

        if (samples.empty())
        {
            std::fprintf(stderr, "[ee-sample] collected 0 samples\n");
            std::fflush(stderr);
            return;
        }

        HANDLE hProc = GetCurrentProcess();
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        const BOOL symOk = SymInitialize(hProc, nullptr, TRUE);

        HMODULE mainMod = GetModuleHandleA(nullptr);
        MODULEINFO mainInfo{};
        GetModuleInformation(hProc, mainMod, &mainInfo, sizeof(mainInfo));
        const uintptr_t mainBase = reinterpret_cast<uintptr_t>(mainInfo.lpBaseOfDll);
        const uintptr_t mainEnd = mainBase + mainInfo.SizeOfImage;

        std::unordered_map<uintptr_t, std::pair<std::string, const char *>> cache;
        std::unordered_map<std::string, uint64_t> symCounts;
        std::unordered_map<std::string, uint64_t> catCounts;

        alignas(SYMBOL_INFO) uint8_t symBuf[sizeof(SYMBOL_INFO) + 512]{};
        auto *symInfo = reinterpret_cast<SYMBOL_INFO *>(symBuf);

        for (uintptr_t rip : samples)
        {
            auto it = cache.find(rip);
            if (it == cache.end())
            {
                const bool inMain = (rip >= mainBase && rip < mainEnd);
                std::string name;
                std::memset(symBuf, 0, sizeof(SYMBOL_INFO));
                symInfo->SizeOfStruct = sizeof(SYMBOL_INFO);
                symInfo->MaxNameLen = 500;
                DWORD64 disp = 0;
                if (SymFromAddr(hProc, static_cast<DWORD64>(rip), &disp, symInfo) && symInfo->NameLen > 0)
                {
                    name.assign(symInfo->Name, symInfo->NameLen);
                }
                if (name.empty())
                {
                    char hexBuf[48];
                    if (!inMain)
                    {
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (VirtualQuery(reinterpret_cast<LPCVOID>(rip), &mbi, sizeof(mbi)) && mbi.Type == MEM_PRIVATE)
                            std::snprintf(hexBuf, sizeof(hexBuf), "[JIT_Code_0x%llx]", static_cast<unsigned long long>(rip));
                        else
                            std::snprintf(hexBuf, sizeof(hexBuf), "[External_0x%llx]", static_cast<unsigned long long>(rip));
                    }
                    else
                    {
                        std::snprintf(hexBuf, sizeof(hexBuf), "[Main+0x%llx]", static_cast<unsigned long long>(rip - mainBase));
                    }
                    name = hexBuf;
                }
                const char *cat = classifySymbol(name, inMain, rip);
                it = cache.emplace(rip, std::make_pair(std::move(name), cat)).first;
            }
            ++symCounts[it->second.first];
            ++catCounts[it->second.second];
        }

        if (symOk)
            SymCleanup(hProc);

        const uint64_t total = static_cast<uint64_t>(samples.size());
        std::vector<std::pair<std::string, uint64_t>> sortedCats(catCounts.begin(), catCounts.end());
        std::sort(sortedCats.begin(), sortedCats.end(), [](const auto &a, const auto &b) { return a.second > b.second; });

        std::fprintf(stderr, "\n[ee-sample] window=%d..%ds tid=%u samples=%llu symInit=%d\n",
                     startSec, startSec + durSec, tid, static_cast<unsigned long long>(total), symOk ? 1 : 0);
        for (const auto &kv : sortedCats)
        {
            const double pct = 100.0 * static_cast<double>(kv.second) / static_cast<double>(total);
            std::fprintf(stderr, "[ee-sample:cat] %-18s %6.2f%% (%llu)\n",
                         kv.first.c_str(), pct, static_cast<unsigned long long>(kv.second));
        }

        std::vector<std::pair<std::string, uint64_t>> sortedSyms(symCounts.begin(), symCounts.end());
        std::sort(sortedSyms.begin(), sortedSyms.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        const size_t topN = std::min<size_t>(40u, sortedSyms.size());
        for (size_t i = 0; i < topN; ++i)
        {
            const double pct = 100.0 * static_cast<double>(sortedSyms[i].second) / static_cast<double>(total);
            std::fprintf(stderr, "[ee-sample:top] #%02zu %6.2f%% (%6llu) %s\n",
                         i + 1u, pct, static_cast<unsigned long long>(sortedSyms[i].second), sortedSyms[i].first.c_str());
        }
        std::fflush(stderr);
    }
#endif
} // namespace

void startEeSamplerIfEnabled(std::atomic<bool> &stopFlag)
{
    g_samplerStopPtr = &stopFlag;
#ifdef _WIN32
    if (std::getenv("MSAE_EE_SAMPLE"))
    {
        g_samplerThread = std::thread([&stopFlag]() { runSampler(stopFlag); });
    }
#else
    (void)stopFlag;
#endif
}

void joinEeSampler()
{
    if (g_samplerStopPtr)
        g_samplerStopPtr->store(true, std::memory_order_relaxed);
    if (g_samplerThread.joinable())
        g_samplerThread.join();
}
