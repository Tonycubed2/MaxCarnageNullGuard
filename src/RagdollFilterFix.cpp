#include "PCH.h"
#include "RagdollFilterFix.h"

#include <Windows.h>
#include <atomic>
#include <cstring>
#include <vector>

namespace logger = SKSE::log;

// =====================================================================================
//  Why gored corpses twitch forever (verified in maximum-carnage.dll with its PDB, and in SkyrimSE.exe 1.6.1170)
//
//  Maximum Carnage's limb code (Utilities::Utility::DetachLimb, DetachLimbs and DetachLimbsChar - called by the
//  humanoid Bisection / BodySmash / HeadSmash and every creature's Sever/Decap) runs on a detached background
//  thread and, for each cut bone's ragdoll body, does
//
//        if (body->collidable.broadPhaseHandle.collisionFilterInfo != 0)
//            body->collidable.broadPhaseHandle.collisionFilterInfo = 4;          // hkpEntity + 0x4C
//
//  The game's collision filter (bhkCollisionFilter, SkyrimSE.exe+EB6C50) reads that word as
//      bits 0-6   layer
//      bits 8-12  ragdoll bone index        bit 14  no collision      bit 15  ragdoll bone
//      bits 16-31 system group (the ragdoll's own id)
//  and always lets a body with system group 0 collide with everything. A ragdoll's bones share one system group,
//  and two adjacent bones of it never collide with each other. Writing a plain 4 wipes the group and the bone
//  bits, so the cut bone - still held to its neighbours by the ragdoll's joints - now collides with them. The
//  joints pull it in, the contacts push it out, every physics step, forever: the corpse never stops twitching.
//
//  The game's own way to change a body's layer (NiAVObject::SetCollisionLayer, SkyrimSE.exe+E8EF10) keeps every
//  other bit (new = old & ~0x7F | layer) and then commits the change to the physics world under the world's write
//  lock (SkyrimSE.exe+E82230 -> +E8A230 -> hkpWorld::updateCollisionFilterOnEntity). Carnage does neither.
//
//  The fix: those three writes are patched to call FixedWrite below, which sets the same layer 4 the game's way
//  (the ragdoll's group and bone bits kept) and commits it to the world on the main thread.
//  Sites are found by bytes: "mov dword ptr [rax],4" with an "add rax,4Ch" just before it. Nothing found, or a
//  site that does not look exactly like that: nothing is patched and Carnage runs as before (logged).
// =====================================================================================

namespace RagdollFilterFix
{
	namespace
	{
		constexpr std::uintptr_t kFilterInfoOffset = 0x4C;  // hkpEntity: collidable (+20) . broadPhaseHandle (+24) . collisionFilterInfo (+8)
		constexpr std::uintptr_t kOwnerOffsetAt = 0x40;     // hkpEntity: collidable (+20) . ownerOffset (+20), -0x20 for an entity
		constexpr std::uintptr_t kUserDataAt = 0x18;        // hkpWorldObject::userData = its bhkWorldObject
		constexpr std::uintptr_t kReferencedAt = 0x10;      // bhkRefObject: the Havok object it wraps
		constexpr std::uint32_t  kLayerMask = 0x7F;
		constexpr std::uint32_t  kCarnageLayer = 4;         // what Carnage writes
		constexpr std::size_t    kLookBack = 40;            // "add rax,4Ch" must be this close before the write

		const std::uint8_t kWrite[6] = { 0xC7, 0x00, 0x04, 0x00, 0x00, 0x00 };  // mov dword ptr [rax],4
		const std::uint8_t kAddRax4C[4] = { 0x48, 0x83, 0xC0, 0x4C };            // add rax,4Ch

		std::atomic<std::uint32_t> g_fixed{ 0 };
		std::atomic<std::uint32_t> g_committed{ 0 };
		std::atomic<std::uint32_t> g_skippedCommit{ 0 };

		// SkyrimSE.exe+E82230 (AE ID 77794): commit a changed collision filter of a bhkWorldObject to its world.
		using Commit_t = void (*)(RE::bhkRigidBody*);
		Commit_t g_commit = nullptr;

		void QueueCommit(std::uintptr_t a_hkp)
		{
			if (!g_commit) {
				g_skippedCommit.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			auto* bhk = *reinterpret_cast<RE::bhkRigidBody**>(a_hkp + kUserDataAt);
			if (!bhk || *reinterpret_cast<std::uintptr_t*>(reinterpret_cast<std::uintptr_t>(bhk) + kReferencedAt) != a_hkp) {
				g_skippedCommit.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			RE::NiPointer<RE::bhkRigidBody> keep{ bhk };  // alive until the task ran
			auto* tasks = SKSE::GetTaskInterface();
			if (!tasks) {
				g_skippedCommit.fetch_add(1, std::memory_order_relaxed);
				return;
			}
			tasks->AddTask([keep]() {
				// still the same Havok body, and still in a world: commit the filter like the game does
				const auto hkp = *reinterpret_cast<std::uintptr_t*>(reinterpret_cast<std::uintptr_t>(keep.get()) + kReferencedAt);
				if (hkp && *reinterpret_cast<void**>(hkp + 0x10)) {  // hkpWorldObject::world
					g_commit(keep.get());
					g_committed.fetch_add(1, std::memory_order_relaxed);
				}
			});
		}

		// Called from the patched sites (on Carnage's thread) with the address of the body's collisionFilterInfo.
		void __cdecl FixedWrite(std::uint32_t* a_info)
		{
			const std::uint32_t old = *a_info;
			const std::uint32_t now = (old & ~kLayerMask) | kCarnageLayer;
			*a_info = now;  // the layer Carnage wants, the ragdoll's group and bone bits kept

			const auto hkp = reinterpret_cast<std::uintptr_t>(a_info) - kFilterInfoOffset;
			const auto n = g_fixed.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 20 || n % 200 == 0) {
				logger::info("RagdollFilterFix: limb body {:X}: collision filter {:08X} -> {:08X} (Carnage would have written 00000004) [#{}]",
					hkp, old, now, n);
			}
			if (*reinterpret_cast<std::int8_t*>(hkp + kOwnerOffsetAt) == -0x20) {  // a real hkpEntity
				QueueCommit(hkp);
			} else {
				g_skippedCommit.fetch_add(1, std::memory_order_relaxed);
			}
		}

		// Machine-code stub the patched sites call: rax = &collisionFilterInfo. Keeps every volatile register.
		std::vector<std::uint8_t> BuildStub(std::uintptr_t a_target)
		{
			std::vector<std::uint8_t> s = {
				0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,  // push rax rcx rdx r8 r9 r10 r11
				0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00,                          // sub rsp, 80h (shadow + 6 xmm)
				0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20,                                // movdqu [rsp+20h], xmm0
				0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30,                                // movdqu [rsp+30h], xmm1
				0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40,                                // movdqu [rsp+40h], xmm2
				0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50,                                // movdqu [rsp+50h], xmm3
				0xF3, 0x0F, 0x7F, 0x64, 0x24, 0x60,                                // movdqu [rsp+60h], xmm4
				0xF3, 0x0F, 0x7F, 0x6C, 0x24, 0x70,                                // movdqu [rsp+70h], xmm5
				0x48, 0x89, 0xC1,                                                  // mov rcx, rax
				0x48, 0xB8,                                                        // mov rax, imm64
			};
			for (int i = 0; i < 8; ++i) {
				s.push_back(static_cast<std::uint8_t>(a_target >> (8 * i)));
			}
			const std::uint8_t tail[] = {
				0xFF, 0xD0,                                                        // call rax
				0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20,                                // movdqu xmm0, [rsp+20h]
				0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30,                                // movdqu xmm1, [rsp+30h]
				0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40,                                // movdqu xmm2, [rsp+40h]
				0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50,                                // movdqu xmm3, [rsp+50h]
				0xF3, 0x0F, 0x6F, 0x64, 0x24, 0x60,                                // movdqu xmm4, [rsp+60h]
				0xF3, 0x0F, 0x6F, 0x6C, 0x24, 0x70,                                // movdqu xmm5, [rsp+70h]
				0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00,                          // add rsp, 80h
				0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,  // pop r11 r10 r9 r8 rdx rcx rax
				0xC3,                                                              // ret
			};
			s.insert(s.end(), std::begin(tail), std::end(tail));
			return s;
		}

		// Executable memory within +-2 GB of the module, so a 5-byte call can reach it.
		void* AllocNear(std::uintptr_t a_near, std::size_t a_size)
		{
			SYSTEM_INFO si{};
			GetSystemInfo(&si);
			const std::uintptr_t gran = si.dwAllocationGranularity;
			const std::uintptr_t lo = a_near > 0x7FF00000 ? a_near - 0x7FF00000 : gran;
			const std::uintptr_t hi = a_near + 0x7FF00000;
			for (std::uintptr_t at = (a_near & ~(gran - 1)); at > lo; at -= gran) {  // below the module first
				MEMORY_BASIC_INFORMATION mbi{};
				if (VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi)) && mbi.State == MEM_FREE) {
					if (auto* p = VirtualAlloc(reinterpret_cast<void*>(at), a_size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
						return p;
					}
				}
			}
			for (std::uintptr_t at = (a_near & ~(gran - 1)) + gran; at < hi; at += gran) {
				MEMORY_BASIC_INFORMATION mbi{};
				if (VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi)) && mbi.State == MEM_FREE) {
					if (auto* p = VirtualAlloc(reinterpret_cast<void*>(at), a_size, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE)) {
						return p;
					}
				}
			}
			return nullptr;
		}

		bool TextRange(HMODULE a_mod, std::uintptr_t& a_start, std::uintptr_t& a_end)
		{
			const auto base = reinterpret_cast<std::uintptr_t>(a_mod);
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
				return false;
			}
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE) {
				return false;
			}
			const auto* sec = IMAGE_FIRST_SECTION(nt);
			for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
				if (std::memcmp(sec[i].Name, ".text", 5) == 0) {
					a_start = base + sec[i].VirtualAddress;
					a_end = a_start + sec[i].Misc.VirtualSize;
					return true;
				}
			}
			return false;
		}

		std::vector<std::uintptr_t> FindSites(std::uintptr_t a_start, std::uintptr_t a_end)
		{
			std::vector<std::uintptr_t> sites;
			const auto* p = reinterpret_cast<const std::uint8_t*>(a_start);
			const std::size_t n = a_end - a_start;
			for (std::size_t i = kLookBack; i + sizeof(kWrite) <= n; ++i) {
				if (std::memcmp(p + i, kWrite, sizeof(kWrite)) != 0) {
					continue;
				}
				for (std::size_t back = 4; back <= kLookBack; ++back) {
					if (std::memcmp(p + i - back, kAddRax4C, sizeof(kAddRax4C)) == 0) {
						sites.push_back(a_start + i);
						break;
					}
				}
			}
			return sites;
		}
	}

	void Install(bool a_canCommit)
	{
		auto* mod = GetModuleHandleA("maximum-carnage.dll");
		if (!mod) {
			logger::info("RagdollFilterFix: maximum-carnage.dll not loaded - nothing to fix.");
			return;
		}
		std::uintptr_t textStart = 0, textEnd = 0;
		if (!TextRange(mod, textStart, textEnd)) {
			logger::error("RagdollFilterFix: could not read maximum-carnage.dll's sections - not installed.");
			return;
		}
		const auto sites = FindSites(textStart, textEnd);
		if (sites.empty() || sites.size() > 8) {
			logger::warn("RagdollFilterFix: found {} limb filter writes in maximum-carnage.dll (expected 3) - not installed, Carnage runs as before.",
				sites.size());
			return;
		}

		if (!a_canCommit) {
			logger::warn("RagdollFilterFix: Address Library not loaded - the filter is fixed but not re-committed to the physics world.");
		} else if (REL::Module::IsAE()) {
			g_commit = reinterpret_cast<Commit_t>(REL::Relocation<std::uintptr_t>{ REL::ID(77794) }.address());
		} else {
			logger::warn("RagdollFilterFix: not Skyrim AE - the filter is fixed but not re-committed to the physics world.");
		}

		const auto stub = BuildStub(reinterpret_cast<std::uintptr_t>(&FixedWrite));
		auto*      mem = static_cast<std::uint8_t*>(AllocNear(reinterpret_cast<std::uintptr_t>(mod), stub.size()));
		if (!mem) {
			logger::error("RagdollFilterFix: no memory near maximum-carnage.dll for the stub - not installed.");
			return;
		}
		std::memcpy(mem, stub.data(), stub.size());
		DWORD unused = 0;
		VirtualProtect(mem, stub.size(), PAGE_EXECUTE_READ, &unused);
		FlushInstructionCache(GetCurrentProcess(), mem, stub.size());

		std::uint32_t patched = 0;
		for (const auto site : sites) {
			const auto rel = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(mem)) - static_cast<std::int64_t>(site + 5);
			if (rel < INT32_MIN || rel > INT32_MAX) {
				logger::error("RagdollFilterFix: stub out of call range for maximum-carnage.dll+{:X} - site skipped.",
					site - reinterpret_cast<std::uintptr_t>(mod));
				continue;
			}
			std::uint8_t code[6] = { 0xE8, 0, 0, 0, 0, 0x90 };  // call stub; nop
			const auto   rel32 = static_cast<std::int32_t>(rel);
			std::memcpy(code + 1, &rel32, 4);
			DWORD old = 0;
			if (!VirtualProtect(reinterpret_cast<void*>(site), sizeof(code), PAGE_EXECUTE_READWRITE, &old)) {
				continue;
			}
			std::memcpy(reinterpret_cast<void*>(site), code, sizeof(code));
			VirtualProtect(reinterpret_cast<void*>(site), sizeof(code), old, &old);
			FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(site), sizeof(code));
			++patched;
			logger::info("RagdollFilterFix: patched limb filter write at maximum-carnage.dll+{:X}", site - reinterpret_cast<std::uintptr_t>(mod));
		}
		logger::info("RagdollFilterFix: {} of {} sites patched - cut limbs keep their ragdoll's collision group (no endless twitching){}",
			patched, sites.size(), g_commit ? ", changes committed to the physics world on the main thread" : "");
	}
}
