// SPDX-License-Identifier: MIT
#include "core/fex/fex_guest_engine.h"
#include "core/fex/guest_memory_scope.h"
#ifdef LUMEN_GEN4_DIRECT_FEX
#include "core/fex/host_mapping_snapshot.h"
#include <sstream>
#endif
#include "core/guest_cpu/fex_hle_bridge.h"
#include "core/libraries/kernel/sync/host_wait.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/libraries/libc_internal/mspace.h"
#include "core/loader/mspace_malloc_veneer.h"
#if !defined(LUMEN_GEN4_DIRECT_FEX) || defined(__APPLE__)
#include "core/libraries/font/font_driver_abi.h"
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <thread>
#include <semaphore>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

namespace {
using namespace Core;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL line=%d: %s\n", __LINE__, #x); std::abort(); } } while (0)
#if defined(__APPLE__) && defined(LUMEN_GEN4_DIRECT_FEX)
std::atomic<unsigned> atomic_faults{};
static_assert(std::atomic<unsigned>::is_always_lock_free);
void AtomicFault(int signal, siginfo_t* info, void* context) {
    if (Core::Fex::HandleGuestSignal(signal, info, context)) {
        atomic_faults.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    _exit(125);
}
#endif
struct Fixture {
    std::vector<GuestExecutionRange> ranges;
    std::atomic<std::uintptr_t> revoked{};
    static bool Access(void* self, std::uintptr_t address, std::size_t size, bool write) {
        if (address == static_cast<Fixture*>(self)->revoked.load()) return false;
        for (const auto& r : static_cast<Fixture*>(self)->ranges)
            if (address >= r.Begin && address - r.Begin < r.Size && size <= r.Size - (address-r.Begin) && (!write || r.Writable)) return true;
        return false;
    }
    static std::optional<GuestExecutionRange> Executable(void* self, std::uintptr_t address) {
        for (const auto& r : static_cast<Fixture*>(self)->ranges)
            if (r.Executable && address >= r.Begin && address-r.Begin < r.Size) return r;
        return std::nullopt;
    }
};
struct Mapping {
    std::size_t size{static_cast<std::size_t>(sysconf(_SC_PAGESIZE))};
#if defined(LUMEN_GEN4_DIRECT_FEX) && !defined(__APPLE__)
    unsigned char* base{};
    Mapping() {
        static std::atomic<std::uintptr_t> next{0x600000000ULL};
        for (unsigned attempt = 0; attempt < 1024; ++attempt) {
            const auto address = next.fetch_add(size);
            base = static_cast<unsigned char*>(mmap(reinterpret_cast<void*>(address), size,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
            if (base != MAP_FAILED) break;
            CHECK(errno == EEXIST);
        }
        CHECK(base != MAP_FAILED);
        CHECK(Address() >= 0x100000000ULL && Address() + size <= 0x900000000ULL);
    }
#else
    unsigned char* base{};
    explicit Mapping(std::uintptr_t hint = 0)
        : base{static_cast<unsigned char*>(mmap(reinterpret_cast<void*>(hint), size,
                PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0))} {
        CHECK(base != MAP_FAILED);
    }
#endif
    ~Mapping() { CHECK(munmap(base,size)==0); }
    std::uintptr_t Address() const { return reinterpret_cast<std::uintptr_t>(base); }
};
#ifdef LUMEN_GEN4_DIRECT_FEX
void CheckMappingSnapshot() {
    using namespace Fex::detail;
    std::istringstream input{
        "1000-2000 r--p 00000000 00:00 0\n"
        "2000-3000 r-xp 00000000 00:00 0\n"
        "3000-4000 rw-p 00000000 00:00 0\n"
        "5000-6000 rw-s 00000000 00:00 0\n"
        "6000-6000 ---p 00000000 00:00 0\n"
        "6000-7000 --xp 00000000 00:00 0\n"};
    const auto snapshot = ParseHostMappings(input);
    CHECK(snapshot && snapshot->size() == 5);
    CHECK(CheckHostMapping(*snapshot, 0x1000, 0x2000, true, false) == HostMappingResult::Valid);
    CHECK(CheckHostMapping(*snapshot, 0x1000, 0x2001, true, false) == HostMappingResult::CodePermission);
    CHECK(CheckHostMapping(*snapshot, 0x3000, 0x1000, false, true) == HostMappingResult::Valid);
    CHECK(CheckHostMapping(*snapshot, 0x5000, 0x1000, false, true) == HostMappingResult::Valid);
    CHECK(CheckHostMapping(*snapshot, 0x3000, 0x2001, false, true) == HostMappingResult::Gap);
    CHECK(CheckHostMapping(*snapshot, 0x4000, 1, false, false) == HostMappingResult::Gap);
    CHECK(CheckHostMapping(*snapshot, 0x6000, 0x1001, false, false) == HostMappingResult::Gap);
    CHECK(CheckHostMapping(*snapshot, 0x3000, 1, true, false) == HostMappingResult::CodePermission);
    CHECK(CheckHostMapping(*snapshot, 0x6000, 1, true, false) == HostMappingResult::CodePermission);
    CHECK(CheckHostMapping(*snapshot, 0x2000, 1, false, true) == HostMappingResult::WritePermission);
    CHECK(CheckHostMapping(*snapshot, UINTPTR_MAX - 1, 3, false, false) == HostMappingResult::Gap);
    CHECK(CheckHostMapping(*snapshot, 0x1000, 0, true, false) == HostMappingResult::Gap);
    for (const auto* invalid : {
        "", "garbage\n", "1000-2000 rw-p\nmalformed\n",
        "1000-2000 rw-p\n1800-3000 r--p\n", "3000-4000 rw-p\n1000-2000 r--p\n",
        "2000-1000 rw-p\n", "10000000000000000-20000000000000000 rw-p\n",
        "1000-2000 rw-z\n", "1000-2000 r--\n", "1000-1000 r--p\n"}) {
        std::istringstream malformed{invalid};
        CHECK(!ParseHostMappings(malformed));
    }
    std::istringstream failed{"1000-2000 r--p\n"};
    failed.setstate(std::ios::badbit);
    CHECK(!ParseHostMappings(failed));
}
#endif
std::uint64_t Sum(std::uint64_t a,std::uint64_t b,std::uint64_t c,std::uint64_t d,std::uint64_t e,std::uint64_t f,std::uint64_t g) { return a+b+c+d+e+f+g; }
double Scale(double input) { return input*2.0; }
Fex::GuestEngine* engine{};
std::uintptr_t callback{};
std::uintptr_t signal_callback{};
#ifdef LUMEN_GEN4_DIRECT_FEX
bool signal_state_queue_on_return{};
double signal_state_input{};
double SignalStateScale(double input) {
    signal_state_input = input;
    if (signal_state_queue_on_return)
        CHECK(Fex::DeliverGuestOrbisSignal(30, nullptr, nullptr, signal_callback));
    return input * 2.0;
}
#endif

void NativeSignal(int, siginfo_t* info, void* context) {
    Core::Fex::DeliverGuestOrbisSignal(30, info, context, signal_callback);
}
std::atomic<bool> wait_entered{};
std::binary_semaphore wait_release{0};
std::binary_semaphore callback_publication{0};
bool publish_during_callback{};
#ifdef LUMEN_GEN4_DIRECT_FEX
bool signal_wait_blocked{};
std::uint64_t AwaitSignal(std::uint64_t address) {
    auto* words = reinterpret_cast<std::uint64_t*>(address);
    // Exercise the empty boundary repeatedly before the sender can queue a
    // signal. This must not invoke the guest handler or alter HLE state.
    for (unsigned i = 0; i < 256; ++i) {
        Core::Fex::FlushPendingGuestOrbisSignal();
        CHECK(words[1] == 0);
    }
    sigset_t previous_mask{};
    if (signal_wait_blocked) {
        sigset_t blocked{};
        CHECK(sigemptyset(&blocked) == 0);
        CHECK(sigaddset(&blocked, SIGUSR1) == 0);
        CHECK(pthread_sigmask(SIG_BLOCK, &blocked, &previous_mask) == 0);
    }
    std::atomic_ref{words[0]}.store(1, std::memory_order_release);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    if (signal_wait_blocked) {
        while (std::atomic_ref{words[3]}.load(std::memory_order_acquire) == 0) {
            Core::Fex::FlushPendingGuestOrbisSignal();
            CHECK(words[1] == 0);
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        sigset_t pending{};
        CHECK(sigpending(&pending) == 0);
        CHECK(sigismember(&pending, SIGUSR1) == 1);
        for (unsigned i = 0; i < 256; ++i) {
            Core::Fex::FlushPendingGuestOrbisSignal();
            CHECK(words[1] == 0);
        }
        CHECK(pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr) == 0);
    }
    while (std::atomic_ref{words[1]}.load(std::memory_order_acquire) == 0) {
        Core::Fex::FlushPendingGuestOrbisSignal();
        CHECK(std::chrono::steady_clock::now() < deadline);
        std::this_thread::yield();
    }
    return 0;
}
#endif
std::uintptr_t unchanged_code_base{};
std::size_t unchanged_code_size{};
std::uint64_t AwaitCallbackPublication() {
    CHECK(Libraries::Kernel::NativeHostWait([] {
        return callback_publication.try_acquire_for(std::chrono::seconds{5});
    }));
    return 71;
}
std::uint64_t WaitAndValidate(std::uint64_t output) {
    CHECK(Core::GuestCpu::ValidateHlePointer(reinterpret_cast<void*>(output), 8, true));
    wait_entered.store(true);
    const bool released = Libraries::Kernel::NativeHostWait([] {
        return wait_release.try_acquire_for(std::chrono::seconds{5});
    });
    CHECK(released);
    CHECK(!Libraries::Kernel::ValidateWaitOutput(reinterpret_cast<void*>(output), 8));
    return 99;
}
std::uint64_t Nested(std::uint64_t input) {
    CHECK(GuestCpu::IsGuestHleCallActive());
    const std::array<std::uint64_t,1> args{input};
    std::thread publisher;
    if (publish_during_callback) {
        publisher = std::thread([] {
            {
                Fex::MemoryMutationScope mutation;
                CHECK(mutation.Valid());
                if (unchanged_code_base != 0) {
                    // The loader may restore host RX without changing guest
                    // access or replacing a suspended continuation's mapping.
                    CHECK(mprotect(reinterpret_cast<void*>(unchanged_code_base),
                                   unchanged_code_size, PROT_READ) == 0);
                    Fex::MemoryMutationScope::PublishCurrent(
                        unchanged_code_base, unchanged_code_size, false);
                }
            }
            callback_publication.release();
        });
    }
    auto result=engine->CallGuest(callback,args);
    CHECK(std::holds_alternative<GuestExecutionState>(result));
    if (publisher.joinable()) publisher.join();
    CHECK(GuestCpu::IsGuestHleCallActive());
    return std::get<GuestExecutionState>(result).Gpr[0];
}
float* mixed_outputs{};
std::uint64_t* stack_output{};
std::uint64_t StackOutputCallback() {
    // The Font open callback's output pointer is its seventh INTEGER argument.
    const std::array<std::uint64_t, 7> args{1, 2, 3, 4, 5, 6,
        reinterpret_cast<std::uintptr_t>(stack_output)};
    const auto result = engine->CallGuest(callback, args);
    CHECK(std::holds_alternative<GuestExecutionState>(result));
    CHECK(*stack_output == 21);
    return std::get<GuestExecutionState>(result).Gpr[0];
}
#if defined(LUMEN_GEN4_DIRECT_FEX) && !defined(__APPLE__)
std::uint64_t CallbackBounds() {
    const std::array<std::uint64_t, 8> arguments{};
    const auto rejected = engine->CallGuest(callback, arguments);
    CHECK(std::holds_alternative<Fex::EngineFailure>(rejected));
    CHECK(std::get<Fex::EngineFailure>(rejected).Stage == Fex::EngineStage::Request);
    CHECK(std::get<Fex::EngineFailure>(rejected).Error == E2BIG);
    return 81;
}
#else
std::uint64_t MixedCallback(std::uint64_t with_dpi) {
    const float x = with_dpi ? 1.25f : -0.0f;
    const float y = with_dpi ? -3.5f : std::bit_cast<float>(std::uint32_t{0x7fc12345});
    const auto args = Libraries::Font::Internal::MakeFontScaleCallbackArguments(
        7, with_dpi != 0, 48, 72, x, y,
        reinterpret_cast<std::uintptr_t>(&mixed_outputs[0]),
        reinterpret_cast<std::uintptr_t>(&mixed_outputs[1]));
    const std::array<std::array<std::uint64_t, 2>, 9> excessive_xmm{};
    const auto rejected = engine->CallGuest(callback, args.Integers(), excessive_xmm);
    CHECK(std::holds_alternative<Fex::EngineFailure>(rejected));
    CHECK(std::get<Fex::EngineFailure>(rejected).Stage == Fex::EngineStage::Request);
    CHECK(std::get<Fex::EngineFailure>(rejected).Error == E2BIG);
    const auto result = engine->CallGuest(callback, args.Integers(), args.xmm);
    CHECK(std::holds_alternative<GuestExecutionState>(result));
    CHECK(std::bit_cast<std::uint32_t>(mixed_outputs[0]) == std::bit_cast<std::uint32_t>(x));
    CHECK(std::bit_cast<std::uint32_t>(mixed_outputs[1]) == std::bit_cast<std::uint32_t>(y));
    return std::get<GuestExecutionState>(result).Gpr[0];
}
#endif
void Append64(std::vector<unsigned char>& code,std::uint64_t value) {
    const auto start=code.size(); code.resize(start+8); std::memcpy(code.data()+start,&value,8);
}
void Call(std::vector<unsigned char>& code,std::uintptr_t target) {
    code.insert(code.end(),{0x48,0xb8}); Append64(code,target); code.insert(code.end(),{0xff,0xd0});
}

void CheckMspaceHle() {
    using namespace Libraries::LibcInternal;
    const char* const policy = std::getenv("LUMEN_ZERO_MSPACE_ALLOCATIONS");
    const bool expect_zero = policy == nullptr || std::strcmp(policy, "0") != 0;

    constexpr unsigned char dirty = 0xa5;
    constexpr std::size_t size = 37;
    alignas(16) std::array<unsigned char, 160> storage;
    storage.fill(dirty);
    auto* const payload = storage.data() + 16;
    void* const arena = MspaceCreate("mspace-contract", payload, 128, 0);
    CHECK(arena != nullptr);
    const auto all_bytes_are = [](auto first, auto last, unsigned char value) {
        return std::all_of(first, last, [value](auto byte) { return byte == value; });
    };

    auto* allocation = static_cast<unsigned char*>(MspaceMalloc(arena, size));
    CHECK(allocation == payload);
    CHECK(MspaceMallocUsableSize(allocation) == size);
    std::fill_n(allocation, size, dirty);
    CHECK(MspaceFree(arena, allocation) == 0);
    CHECK(MspaceMalloc(arena, size) == allocation);
    CHECK(all_bytes_are(storage.data(), payload, dirty));
    CHECK(all_bytes_are(payload, payload + size, expect_zero ? 0 : dirty));
    CHECK(all_bytes_are(payload + size, storage.data() + storage.size(), dirty));

    std::fill_n(allocation, size, 0x53);
    CHECK(MspaceRealloc(arena, allocation, 48) == allocation);
    CHECK(all_bytes_are(allocation, allocation + size, 0x53));
    CHECK(all_bytes_are(allocation + size, allocation + 48, dirty));
    auto* const calloc = static_cast<unsigned char*>(MspaceCalloc(arena, 3, 7));
    CHECK(calloc == allocation + 48);
    CHECK(all_bytes_are(calloc, calloc + 21, 0));
    CHECK(calloc[21] == dirty);
    CHECK(MspaceFree(arena, calloc) == 0);
    CHECK(MspaceFree(arena, allocation) == 0);

    storage.fill(dirty);
    CHECK(MspaceMalloc(arena, SIZE_MAX) == nullptr);
    auto* const empty = static_cast<unsigned char*>(MspaceMalloc(arena, 0));
    CHECK(empty == payload);
    CHECK(all_bytes_are(storage.begin(), storage.end(), dirty));
    CHECK(MspaceFree(arena, empty) == 0);
    CHECK(MspaceDestroy(arena) == 0);
    std::puts("mspace-hle=PASS reuse exact bounds failure zero-size calloc realloc free");
}

void CheckMspaceGuestVeneer(const Mapping& code, const Mapping& stack, const Mapping& scratch,
                           const auto& run) {
    constexpr std::size_t veneer_offset = 96;
    constexpr std::size_t allocator_offset = 144;
    constexpr std::size_t payload_offset = 128;
    constexpr std::size_t canary = 16;
    constexpr std::size_t payload_size = 37;
    constexpr unsigned char dirty = 0xa5;
    struct AllocationCall {
        u64 arena;
        u64 size;
        u64 rsp;
        u64 calls;
        u64 result;
    };
    constexpr u64 arena = 0x1122334455667788;
    const auto payload = scratch.Address() + payload_offset;
    auto* const window = scratch.base + payload_offset - canary;

    const auto check = [&](u64 size, u64 allocation_result) {
        const AllocationCall initial{0, 0, 0, 0, allocation_result};
        std::memcpy(scratch.base, &initial, sizeof(initial));
        std::fill_n(window, canary + payload_size + canary, dirty);

        // The guest caller seeds callee-saved registers and aligns the stack.
        constexpr std::array<unsigned char, 5> mov_register{0xbb, 0xbd, 0xbd, 0xbe, 0xbf};
        constexpr std::array<std::size_t, 5> register_index{3, 5, 13, 14, 15};
        constexpr u64 sentinel = 0x13579bdf02468ace;
        std::vector<unsigned char> program;
        for (std::size_t i = 0; i < mov_register.size(); ++i) {
            program.push_back(i < 2 ? 0x48 : 0x49);
            program.push_back(mov_register[i]);
            Append64(program, sentinel + i);
        }
        program.insert(program.end(), {0x48, 0x83, 0xec, 0x08, 0x48, 0xbe}); // sub rsp,8; movabs rsi,size
        Append64(program, size);
        Call(program, code.Address() + veneer_offset);
        program.insert(program.end(), {0x48, 0x83, 0xc4, 0x08, 0xc3}); // add rsp,8; ret
        CHECK(program.size() <= veneer_offset);
        program.resize(veneer_offset, 0xcc);
        const auto veneer = Loader::MakeZeroMspaceMallocVeneer(code.Address() + allocator_offset);
        program.insert(program.end(), veneer.begin(), veneer.end());
        CHECK(program.size() <= allocator_offset);
        program.resize(allocator_offset, 0xcc);

        // The allocator records its two arguments and stack, then clobbers
        // caller-saved registers before returning the configured pointer.
        program.insert(program.end(), {0x49, 0xba}); // movabs r10,scratch
        Append64(program, scratch.Address());
        program.insert(program.end(), {
            0x49, 0x89, 0x3a,       // mov [r10],rdi
            0x49, 0x89, 0x72, 0x08, // mov [r10+8],rsi
            0x49, 0x89, 0x62, 0x10, // mov [r10+16],rsp
            0x49, 0xff, 0x42, 0x18, // inc qword [r10+24]
            0x31, 0xf6,             // xor esi,esi
            0xb9, 0x7f, 0, 0, 0,   // mov ecx,127
            0x49, 0x8b, 0x42, 0x20, // mov rax,[r10+32]
            0xc3                    // ret
        });

        const auto returned = run(program, arena);
        AllocationCall actual{};
        std::memcpy(&actual, scratch.base, sizeof(actual));
        CHECK(actual.arena == arena && actual.size == size && actual.calls == 1);
        CHECK(actual.rsp % 16 == 8);
        CHECK(returned.Rsp == stack.Address() + stack.size);
        CHECK(returned.Gpr[0] == allocation_result);
        CHECK(returned.Gpr[12] == 0xfedcba9876543210ULL);
        for (std::size_t i = 0; i < register_index.size(); ++i) {
            CHECK(returned.Gpr[register_index[i]] == sentinel + i);
        }
        for (std::size_t i = 0; i < canary + payload_size + canary; ++i) {
            const bool cleared = allocation_result != 0 && i >= canary && i < canary + size;
            CHECK(window[i] == (cleared ? 0 : dirty));
        }
    };

    check(payload_size, payload);
    check(UINT64_MAX, 0);
    check(0, payload);
    std::puts("mspace-guest-veneer=PASS original ABI exact bounds failure zero-size");
}
}
int main() {
    using namespace Core;
    CheckMspaceHle();
#ifdef LUMEN_GEN4_DIRECT_FEX
    CheckMappingSnapshot();
#endif
    // Original newer registry: bounded raw publication plus shared owning lookup.
    auto registry=std::make_unique<GuestCpu::HleCallRegistry>();
    CHECK(!registry->Find(0) && !registry->Find(UINT64_MAX) && !registry->Find(65536));
    CHECK(!registry->FindRaw(0) && !registry->FindRaw(UINT64_MAX) && !registry->FindRaw(65536));
    auto sum=registry->Register(GuestCpu::MakeHleCallAdapter(Sum),"sum");
    auto scale=registry->Register(GuestCpu::MakeHleCallAdapter(Scale),"scale");
    auto nested=registry->Register(GuestCpu::MakeHleCallAdapter(Nested),"nested");
    auto wait=registry->Register(GuestCpu::MakeHleCallAdapter(WaitAndValidate),"wait-readmission");
    auto publication=registry->Register(GuestCpu::MakeHleCallAdapter(AwaitCallbackPublication),"callback-publication");
#if defined(LUMEN_GEN4_DIRECT_FEX) && !defined(__APPLE__)
    auto mixed=registry->Register(GuestCpu::MakeHleCallAdapter(CallbackBounds),"callback-bounds");
#else
    auto mixed=registry->Register(GuestCpu::MakeHleCallAdapter(MixedCallback),"mixed-callback");
#endif
    auto stackOutput=registry->Register(GuestCpu::MakeHleCallAdapter(StackOutputCallback),"stack-output-callback");
    CHECK(sum && scale && nested && mixed && stackOutput && sum->Operation()==1 && nested->Operation()==3);
    CHECK(!registry->Register({},"null"));
    std::atomic<bool> stop{};
    std::thread reader([&] { while(!stop.load()) { CHECK(registry->Find(1)==sum); CHECK(registry->FindRaw(1)==sum.get()); } });
#ifdef LUMEN_GEN4_DIRECT_FEX
    auto signalWait = registry->Register(GuestCpu::MakeHleCallAdapter(AwaitSignal), "signal-wait");
    CHECK(signalWait);
    auto signalStateScale = registry->Register(
        GuestCpu::MakeHleCallAdapter(SignalStateScale), "signal-state-scale");
    CHECK(signalStateScale);
    constexpr unsigned firstEntry = 10;
#else
    constexpr unsigned firstEntry = 8;
#endif
    for (unsigned id=firstEntry;id<=65535;++id) CHECK(registry->Register(GuestCpu::MakeHleCallAdapter(Scale),"entry")->Operation()==id);
    stop.store(true); reader.join(); CHECK(registry->Find(65535));
    CHECK(registry->FindRaw(65535) == registry->Find(65535).get());
    CHECK(!registry->Register(GuestCpu::MakeHleCallAdapter(Scale), "exhausted"));
    CHECK(!registry->FindRaw(65536));
    CHECK(!registry->Find(65537));
    {
        auto temporary = std::make_unique<GuestCpu::HleCallRegistry>();
        auto registered = temporary->Register(GuestCpu::MakeHleCallAdapter(Scale), "retained");
        // The reference does not reject registering the same adapter twice.
        auto duplicate = temporary->Register(registered, "retained");
        CHECK(duplicate == registered && registered->Operation() == 2);
        CHECK(temporary->FindRaw(1) == registered.get());
        CHECK(temporary->FindRaw(2) == registered.get());
        duplicate.reset();
        std::weak_ptr<GuestCpu::HleCallAdapter> observer = registered;
        auto retained = temporary->Find(registered->Operation());
        registered.reset();
        temporary.reset();
        CHECK(!observer.expired() && retained->Name() == "retained");
        retained.reset();
        CHECK(observer.expired());
    }

    Fixture fixture;
    GuestCpu::HleVeneerAllocator veneers;
    const auto makeVeneer=[&](auto& adapter) {
        const auto result=veneers.Allocate(*adapter); CHECK(std::holds_alternative<u64>(result));
        return std::get<u64>(result);
    };
    const auto mixedVeneer=makeVeneer(mixed);
    const auto stackOutputVeneer=makeVeneer(stackOutput);
    const auto sumVeneer=makeVeneer(sum), scaleVeneer=makeVeneer(scale), nestedVeneer=makeVeneer(nested), waitVeneer=makeVeneer(wait);
    const auto publicationVeneer=makeVeneer(publication);
#ifdef LUMEN_GEN4_DIRECT_FEX
    const auto signalWaitVeneer = makeVeneer(signalWait);
    const auto signalStateVeneer = makeVeneer(signalStateScale);
#endif
    fixture.ranges=veneers.GetExecutableRanges();
    Mapping code, tls;
#if defined(__APPLE__) && defined(LUMEN_GEN4_DIRECT_FEX)
    // Exercise deferred delivery on a guest stack above the native GPU carveout.
    Mapping stack{0x9000000000ULL};
    CHECK(stack.Address() >= 0x9000000000ULL);
#else
    Mapping stack;
#endif
    fixture.ranges.push_back({code.Address(),code.size,true,false});
    fixture.ranges.push_back({stack.Address(),stack.size,false,true});
    fixture.ranges.push_back({tls.Address(),tls.size,false,true});
    GuestCpu::HleGuestBridge bridge{*registry,Fixture::Access,&fixture,nullptr,nullptr,Fixture::Executable,&fixture};
#if defined(__ANDROID__) && defined(LUMEN_GEN4_DIRECT_FEX)
    {
        GuestCpu::HleCallRegistry failures;
        GuestCpu::HleGuestBridge failure_bridge{failures, Fixture::Access, &fixture, nullptr, nullptr,
                                                Fixture::Executable, &fixture};
        auto missing = failures.Register(GuestCpu::MakeUnsupportedHleCallAdapter(), "missing.service");
        GuestCpu::HleCallFrame frame{};
        frame.operation = missing->Operation();
        const auto known = std::get<Fex::EngineFailure>(failure_bridge.Invoke(frame));
        frame.operation = UINT64_MAX;
        const auto unknown = std::get<Fex::EngineFailure>(failure_bridge.Invoke(frame));
        CHECK(known.Error == ENOSYS && unknown.Error == ENOSYS);
        CHECK(known.FailedHleOperation == missing->Operation());
        CHECK(unknown.FailedHleOperation == UINT64_MAX);
    }
#endif
    auto created=Fex::GuestEngine::Create(bridge); CHECK(std::holds_alternative<std::unique_ptr<Fex::GuestEngine>>(created));
    auto owned=std::move(std::get<std::unique_ptr<Fex::GuestEngine>>(created)); engine=owned.get();
#ifdef LUMEN_GEN4_DIRECT_FEX
    fixture.ranges.push_back(engine->ReturnRange());
    fixture.ranges.push_back(engine->CallbackReturnRange());
    // Every request must observe current host protection, including revocation
    // after a successful request. No process-wide snapshot may authorize it.
    GuestExecutionRequest mapping_request{};
    mapping_request.Rip = code.Address();
    mapping_request.Rsp = stack.Address() + stack.size - 8;
    mapping_request.Rflags = 2;
    mapping_request.MappedRanges = fixture.ranges;
    std::reverse(mapping_request.MappedRanges.begin(), mapping_request.MappedRanges.end());
    const auto validate_request = [&](int expected_error) {
        auto result = engine->CreateThread(mapping_request);
        if (expected_error == 0) {
            CHECK(std::holds_alternative<Fex::GuestEngine::Thread*>(result));
            CHECK(std::holds_alternative<bool>(engine->DestroyThread(
                std::get<Fex::GuestEngine::Thread*>(result))));
        } else {
            CHECK(std::holds_alternative<Fex::EngineFailure>(result));
            CHECK(std::get<Fex::EngineFailure>(result).Stage == Fex::EngineStage::Mapping);
            CHECK(std::get<Fex::EngineFailure>(result).Error == expected_error);
        }
    };
    CHECK(mprotect(code.base, code.size, PROT_READ) == 0);
    validate_request(0);
    CHECK(mprotect(code.base, code.size, PROT_READ | PROT_WRITE) == 0);
    validate_request(EACCES);
    CHECK(mprotect(code.base, code.size, PROT_NONE) == 0);
    validate_request(EACCES);
    CHECK(mprotect(code.base, code.size, PROT_READ) == 0);
    CHECK(mprotect(stack.base, stack.size, PROT_READ) == 0);
    validate_request(EACCES);
    CHECK(mprotect(stack.base, stack.size, PROT_READ | PROT_WRITE) == 0);
    validate_request(0);
    mapping_request.MappedRanges.push_back(mapping_request.MappedRanges.front());
    validate_request(EACCES);
    mapping_request.MappedRanges.pop_back();
    validate_request(0);
    std::puts("direct-map-snapshot=PASS parser permissions holes fresh-request overlap");
#endif
    const auto run=[&](std::span<const unsigned char> bytes, std::uint64_t arg=0, double fp=0.0) {
        {
            Fex::MemoryMutationScope mutation; CHECK(mutation.Valid());
            CHECK(mprotect(code.base,code.size,PROT_READ|PROT_WRITE)==0);
            std::memcpy(code.base,bytes.data(),bytes.size());
            CHECK(mprotect(code.base,code.size,PROT_READ)==0);
            mutation.Publish(code.Address(),code.size);
        }
        const auto ret=engine->ReturnAddress();
        GuestExecutionRequest request{}; request.Rip=code.Address(); request.Rsp=stack.Address()+stack.size-8;
        std::memcpy(reinterpret_cast<void*>(request.Rsp),&ret,8);
        request.Gpr[4]=request.Rsp; request.Gpr[7]=arg; request.Gpr[12]=0xfedcba9876543210ULL;
        request.Rflags=2; request.FsBase=tls.Address(); request.MappedRanges=fixture.ranges;
        std::memcpy(request.Xmm[0].data(),&fp,8);
        auto threadResult=engine->CreateThread(request); CHECK(std::holds_alternative<Fex::GuestEngine::Thread*>(threadResult));
        auto* thread=std::get<Fex::GuestEngine::Thread*>(threadResult);
#ifdef LUMEN_GEN4_DIRECT_FEX
        // The native core exposes executable cache invalidation explicitly.
        CHECK(std::holds_alternative<bool>(engine->Invalidate(*thread, code.Address(), code.size)));
#endif
        auto result=engine->Run(*thread);
        CHECK(std::holds_alternative<GuestExecutionState>(result));
        CHECK(std::holds_alternative<bool>(engine->DestroyThread(thread)));
        return std::get<GuestExecutionState>(result);
    };
    CheckMspaceGuestVeneer(code, stack, tls, run);
    std::vector<unsigned char> sumCode{0x6a,0x07,0xbf,1,0,0,0,0xbe,2,0,0,0,0xba,3,0,0,0,0xb9,4,0,0,0,
        0x41,0xb8,5,0,0,0,0x41,0xb9,6,0,0,0};
    Call(sumCode,sumVeneer); sumCode.insert(sumCode.end(),{0x48,0x83,0xc4,8,0xc3});
    const auto sumResult=run(sumCode); CHECK(sumResult.Gpr[0]==28 && sumResult.Gpr[12]==0xfedcba9876543210ULL);
    std::vector<unsigned char> floatCode{0x48,0x83,0xec,8}; Call(floatCode,scaleVeneer);
    floatCode.insert(floatCode.end(),{0x48,0x83,0xc4,8,0xc3});
    const auto floatResult=run(floatCode,0,1.5); double number{}; std::memcpy(&number,floatResult.Xmm[0].data(),8); CHECK(number==3.0);
#ifdef LUMEN_GEN4_DIRECT_FEX
    // Signals can run on either HLE boundary. Their caller-saved registers are
    // still part of the interrupted instruction's arguments/result. Exercise
    // real guest XMM, x87, DF and rounding state, not a copied-state mock.
    signal_callback = code.Address() + 256;
    std::vector<unsigned char> signalStateCode{0x48,0x83,0xec,0x08,0x48,0xb8};
    Append64(signalStateCode, tls.Address());
    signalStateCode.insert(signalStateCode.end(), {
        0x0f,0xae,0x50,0x20, // ldmxcsr [tls+32]: round nearest
        0xdb,0xe3,0xd9,0xe8  // fninit; fld1
    });
    Call(signalStateCode, signalStateVeneer);
    signalStateCode.insert(signalStateCode.end(), {0x9c,0x5a,0x48,0xb8}); // save RFLAGS
    Append64(signalStateCode, tls.Address());
    signalStateCode.insert(signalStateCode.end(), {
        0x48,0x89,0x50,0x18,       // [tls+24] = RFLAGS
        0x0f,0xae,0x58,0x08,       // stmxcsr [tls+8]
        0xd9,0x78,0x0c,            // fnstcw [tls+12]
        0xdd,0x78,0x0e,            // fnstsw [tls+14]
        0xdd,0x58,0x10,            // fstp double [tls+16]
        0xf2,0x0f,0x10,0x48,0x30,  // xmm1 = [tls+48] = 1.5
        0xf2,0x48,0x0f,0x2d,0xd1,  // cvtsd2si rdx,xmm1: uses live host FPCR
        0x48,0x89,0x50,0x38,       // [tls+56] = rounded value
        0x48,0x83,0xc4,0x08,0xc3
    });
    signalStateCode.resize(256, 0xcc);
    signalStateCode.insert(signalStateCode.end(), {0x48,0xb8});
    Append64(signalStateCode, tls.Address());
    signalStateCode.insert(signalStateCode.end(), {
        0x48,0xff,0x00,            // ++delivered
        0x66,0x0f,0xef,0xc0,       // pxor xmm0,xmm0
        0x0f,0xae,0x50,0x28,       // ldmxcsr [tls+40]: round down
        0xd9,0x68,0x24,            // fldcw [tls+36]: x87 round down
        0xd9,0xee,0xfd,0xc3        // fldz; std; ret
    });
    for (unsigned boundary = 0; boundary < 3; ++boundary) {
        std::memset(tls.base, 0, tls.size);
        const u32 nearest = 0x1f80, down = 0x3f80;
        const u16 x87Down = 0x077f;
        const double value = 1.5;
        std::memcpy(tls.base + 32, &nearest, 4);
        std::memcpy(tls.base + 36, &x87Down, 2);
        std::memcpy(tls.base + 40, &down, 4);
        std::memcpy(tls.base + 48, &value, 8);
        signal_state_input = -1;
        signal_state_queue_on_return = boundary == 2;
        // Queue before Run so the pending signal is delivered by the first
        // real HLE entry. The return case queues from the HLE implementation.
        if (boundary == 1)
            CHECK(Fex::DeliverGuestOrbisSignal(30, nullptr, nullptr, signal_callback));
        const auto signalStateResult = run(signalStateCode, 0, value);
        double returned{}, x87Value{};
        u64 delivered{}, flags{}, rounded{};
        u32 mxcsr{};
        u16 fcw{}, fsw{};
        std::memcpy(&returned, signalStateResult.Xmm[0].data(), 8);
        std::memcpy(&delivered, tls.base, 8);
        std::memcpy(&mxcsr, tls.base + 8, 4);
        std::memcpy(&fcw, tls.base + 12, 2);
        std::memcpy(&fsw, tls.base + 14, 2);
        std::memcpy(&x87Value, tls.base + 16, 8);
        std::memcpy(&flags, tls.base + 24, 8);
        std::memcpy(&rounded, tls.base + 56, 8);
        CHECK(delivered == (boundary ? 1u : 0u));
        CHECK(signalStateResult.Gpr[12] == 0xfedcba9876543210ULL);
        CHECK(signal_state_input == value && returned == 3.0);
        CHECK(mxcsr == nearest && fcw == 0x037f);
        CHECK(((fsw >> 11) & 7) == 7 && x87Value == 1.0);
        CHECK((flags & (1u << 10)) == 0 && rounded == 2);
    }
    signal_state_queue_on_return = false;
    std::memset(tls.base, 0, tls.size);
    std::puts("signal-state=PASS entry return XMM x87 FCW MXCSR DF native-rounding");
#endif
    // A callback with seven INTEGER arguments reads its final output pointer
    // from [rsp+8], while the first six remain in the SysV argument registers.
    auto* stackOutputWords = reinterpret_cast<std::uint64_t*>(tls.base + 64);
    stackOutputWords[0] = 0x1122334455667788ULL;
    stackOutputWords[1] = 0;
    stackOutputWords[2] = 0x8877665544332211ULL;
    stack_output = &stackOutputWords[1];
    std::vector<unsigned char> stackOutputCode{0x48,0x83,0xec,8};
    Call(stackOutputCode,stackOutputVeneer);
    stackOutputCode.insert(stackOutputCode.end(),{0x48,0x83,0xc4,8,0xc3});
    stackOutputCode.resize(128,0xcc);
    callback=code.Address()+128;
    // r10=[rsp+8]; rax=rdi+rsi+rdx+rcx+r8+r9; [r10]=rax; ret
    stackOutputCode.insert(stackOutputCode.end(),{0x4c,0x8b,0x54,0x24,8,
        0x48,0x89,0xf8,0x48,0x01,0xf0,0x48,0x01,0xd0,0x48,0x01,0xc8,
        0x4c,0x01,0xc0,0x4c,0x01,0xc8,0x49,0x89,0x02,0xc3});
    CHECK(run(stackOutputCode).Gpr[0]==21);
    CHECK(stackOutputWords[0]==0x1122334455667788ULL);
    CHECK(stackOutputWords[2]==0x8877665544332211ULL);
#if defined(LUMEN_GEN4_DIRECT_FEX) && !defined(__APPLE__)
    std::vector<unsigned char> boundsCode{0x48,0x83,0xec,8};
    Call(boundsCode, mixedVeneer);
    boundsCode.insert(boundsCode.end(), {0x48,0x83,0xc4,8,0xc3});
    CHECK(run(boundsCode).Gpr[0] == 81);
#else
    // Fixed mixed SysV arguments use independent INTEGER/SSE positions. Exercise
    // both Font signatures through a real nested translated callback, preserving
    // float32 NaN payload/negative zero and the parent's unrelated XMM state.
    mixed_outputs = reinterpret_cast<float*>(tls.base + 32);
    for (const bool with_dpi : {false, true}) {
        std::vector<unsigned char> mixedCode{0x48,0x83,0xec,8};
        Call(mixedCode, mixedVeneer);
        mixedCode.insert(mixedCode.end(),{0x48,0x83,0xc4,8,0xc3});
        mixedCode.resize(128,0xcc);
        callback=code.Address()+128;
        if (with_dpi) {
            // movss [rcx],xmm0; movss [r8],xmm1; rax=rdi+rsi+rdx; ret
            mixedCode.insert(mixedCode.end(),{0xf3,0x0f,0x11,0x01,0xf3,0x41,0x0f,0x11,0x08,
                0x48,0x89,0xf0,0x48,0x01,0xd0,0x48,0x01,0xf8,0xc3});
        } else {
            // movss [rsi],xmm0; movss [rdx],xmm1; rax=rdi; ret
            mixedCode.insert(mixedCode.end(),{0xf3,0x0f,0x11,0x06,0xf3,0x0f,0x11,0x0a,
                0x48,0x89,0xf8,0xc3});
        }
        const auto result=run(mixedCode,with_dpi,1.5);
        CHECK(result.Gpr[0] == (with_dpi ? 127 : 7));
        double parent_fp{};
        std::memcpy(&parent_fp,result.Xmm[0].data(),sizeof(parent_fp));
        CHECK(parent_fp == 1.5);
    }
#endif
    // The callback resides later in the same immutable executable allocation.
    std::vector<unsigned char> nestedCode{0x48,0x83,0xec,8}; Call(nestedCode,nestedVeneer);
    nestedCode.insert(nestedCode.end(),{0x48,0x83,0xc4,8,0xc3});
    nestedCode.resize(128,0xcc); callback=code.Address()+128;
    nestedCode.insert(nestedCode.end(),{0x48,0x8d,0x47,3,0xc3});
    CHECK(run(nestedCode,10).Gpr[0]==13);
    // The nested callback waits for an independent publisher. Keeping the
    // parent HLE reader would prevent that publisher from ever progressing.
    nestedCode.resize(128);
    nestedCode.insert(nestedCode.end(), {0x48,0x83,0xec,8});
    Call(nestedCode,publicationVeneer);
    nestedCode.insert(nestedCode.end(), {0x48,0x83,0xc4,8,0xc3});
    publish_during_callback = true;
    CHECK(run(nestedCode).Gpr[0]==71);
    unchanged_code_base = code.Address();
    unchanged_code_size = code.size;
    CHECK(run(nestedCode).Gpr[0]==71);
    unchanged_code_base = 0;
    publish_during_callback = false;
    CHECK(!GuestCpu::IsGuestHleCallActive());
    const std::uint64_t tlsValue=0x123456789abcdef0ULL; std::memcpy(tls.base,&tlsValue,8);
    constexpr std::array<unsigned char,10> tlsCode{0x64,0x48,0x8b,0x04,0x25,0,0,0,0,0xc3};
    CHECK(run(tlsCode).Gpr[0]==tlsValue);
    constexpr std::array<unsigned char,11> flagsCode{0x48,0x31,0xc0,0x48,0x83,0xe8,1,0xf9,0x90,0x90,0xc3};
    const auto flags=run(flagsCode); CHECK((flags.Rflags & 0x81)==0x81);
#if defined(__APPLE__) && defined(LUMEN_GEN4_DIRECT_FEX)
    // Apple hosts expose a virtual TSC_AUX shared by RDTSCP and RDPID.
    constexpr unsigned char timestamp[] = {0x0f, 0x01, 0xf9, 0xc3}; // rdtscp; ret
    constexpr unsigned char processorId[] = {0xf3, 0x0f, 0xc7, 0xf8, 0xc3}; // rdpid eax; ret
    const auto firstTimestamp = run(timestamp);
    const auto secondTimestamp = run(timestamp);
    const auto firstTicks = (firstTimestamp.Gpr[2] << 32) | firstTimestamp.Gpr[0];
    const auto secondTicks = (secondTimestamp.Gpr[2] << 32) | secondTimestamp.Gpr[0];
    CHECK(firstTicks > 0 && secondTicks > firstTicks);
    CHECK(firstTimestamp.Gpr[1] == secondTimestamp.Gpr[1]);
    CHECK(run(processorId).Gpr[0] == firstTimestamp.Gpr[1]);
    std::puts("darwin-rdtscp-rdpid=PASS counter and virtual processor ID");

    // An actual unaligned LSE compare/exchange enters the Darwin SIGBUS
    // patcher. It must publish patched JIT instructions under per-thread W^X
    // and resume the x86 operation without touching neighboring guest bytes.
    struct sigaction atomic_action{}, previous_bus{};
    atomic_action.sa_sigaction = AtomicFault;
    atomic_action.sa_flags = SA_SIGINFO;
    sigemptyset(&atomic_action.sa_mask);
    CHECK(sigaction(SIGBUS, &atomic_action, &previous_bus) == 0);
    constexpr std::uint64_t atomic_initial = 0x1122334455667788ULL;
    constexpr std::uint64_t atomic_desired = 0x8877665544332211ULL;
    std::vector<unsigned char> atomicCode{0x48, 0xb8}; Append64(atomicCode, atomic_initial);
    atomicCode.insert(atomicCode.end(), {0x48, 0xb9}); Append64(atomicCode, atomic_desired);
    atomicCode.insert(atomicCode.end(), {0xf0, 0x48, 0x0f, 0xb1, 0x0f, 0xc3});
    for (const size_t offset : {size_t{1}, size_t{15}}) {
        std::memset(tls.base, 0x5a, 64);
        std::memcpy(tls.base + offset, &atomic_initial, sizeof(atomic_initial));
        const auto atomic = run(atomicCode, tls.Address() + offset);
        CHECK(atomic.Gpr[0] == atomic_initial && (atomic.Rflags & 0x40) != 0);
        std::uint64_t observed{};
        std::memcpy(&observed, tls.base + offset, sizeof(observed));
        CHECK(observed == atomic_desired);
        for (size_t index = 0; index < 64; ++index)
            if (index < offset || index >= offset + 8) CHECK(tls.base[index] == 0x5a);
    }
    CHECK(atomic_faults.load() >= 1);
    CHECK(sigaction(SIGBUS, &previous_bus, nullptr) == 0);
    std::printf("darwin-unaligned-atomic=PASS same-granule cross-granule jit-wx neighbors faults=%u\n", atomic_faults.load());
#endif
    // A publisher must progress while HLE is blocked over native state. A
    // mapping revoked in that epoch must be rejected before any output write.
    std::thread publisher([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!wait_entered.load()) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        {
            Fex::MemoryMutationScope mutation; CHECK(mutation.Valid());
            fixture.revoked.store(tls.Address());
            mutation.Publish(tls.Address(), tls.size, true);
        }
        wait_release.release();
    });
    std::vector<unsigned char> waitCode{0x48,0x83,0xec,8}; Call(waitCode,waitVeneer);
    waitCode.insert(waitCode.end(),{0x48,0x83,0xc4,8,0xc3});
    CHECK(run(waitCode,tls.Address()).Gpr[0]==99);
    publisher.join();
    // A synchronous worker shares its owner's epoch and hands publication
    // back before the owner reopens CPU admission.
    Mapping delegated;
    {
        Fex::MemoryMutationScope owner; CHECK(owner.Valid());
        std::thread worker([&] {
            Fex::MemoryMutationScope::SynchronousDelegate delegate{owner};
            Fex::MemoryMutationScope nested; CHECK(nested.Valid());
            delegated.base[0] = 0x7a;
            nested.Publish(delegated.Address(), delegated.size);
        });
        worker.join();
    }
    CHECK(delegated.base[0] == 0x7a);
    // Interrupt a loop with no HLE calls. Delivery must use a reconstructed
    // guest boundary, enter the guest handler, and resume the original GPRs.
    fixture.revoked.store(0);
    std::memset(tls.base, 0, tls.size);
    signal_callback = code.Address() + 256;
    struct sigaction signal_action{}, old_signal_action{};
    signal_action.sa_sigaction = NativeSignal;
    signal_action.sa_flags = SA_SIGINFO;
    sigemptyset(&signal_action.sa_mask);
    CHECK(sigaction(SIGUSR1, &signal_action, &old_signal_action) == 0);
    const auto host_thread = std::bit_cast<std::uintptr_t>(pthread_self());
#ifdef LUMEN_GEN4_DIRECT_FEX
    // This engine delivers signals at HLE boundaries; interruption of a pure
    // translated loop belongs to the shared adapter's separate contract.
    std::vector<unsigned char> signalCode{0x48, 0x83, 0xec, 8, 0x48, 0xbf};
    Append64(signalCode, tls.Address());
    Call(signalCode, signalWaitVeneer);
    signalCode.insert(signalCode.end(), {0x48, 0x83, 0xc4, 8});
#else
    std::vector<unsigned char> signalCode{0x48, 0xb8}; Append64(signalCode, tls.Address());
    signalCode.insert(signalCode.end(), {0x48, 0xc7, 0x00, 1, 0, 0, 0}); // entered=1
    signalCode.insert(signalCode.end(), {0x83, 0x78, 8, 0, 0x74, 0xfa}); // while (!delivered)
#endif
    signalCode.insert(signalCode.end(), {0x48, 0xb8}); Append64(signalCode, 0x1234567);
    signalCode.push_back(0xc3);
    signalCode.resize(256, 0xcc);
    signalCode.insert(signalCode.end(), {0x48, 0xb8}); Append64(signalCode, tls.Address() + 8);
    signalCode.insert(signalCode.end(), {0x48, 0x89, 0x38, 0x48, 0x8b, 0x8e}); // delivered=signal, rcx=context.r12
    const uint32_t r12Offset = offsetof(Libraries::Kernel::Ucontext, uc_mcontext) +
        offsetof(Libraries::Kernel::Mcontext, mc_r12);
    const auto displacement = signalCode.size(); signalCode.resize(displacement + 4);
    std::memcpy(signalCode.data() + displacement, &r12Offset, 4);
    signalCode.insert(signalCode.end(), {0x48, 0x89, 0x48, 8, 0xc3});
#ifdef LUMEN_GEN4_DIRECT_FEX
    sigset_t signal_set{}, original_mask{};
    CHECK(sigemptyset(&signal_set) == 0);
    CHECK(sigaddset(&signal_set, SIGUSR1) == 0);
    CHECK(pthread_sigmask(SIG_UNBLOCK, &signal_set, &original_mask) == 0);
    // Repeated real cross-thread arrival races with the empty polling path;
    // the final run keeps SIGUSR1 pending in the host kernel until unblocked.
    for (unsigned attempt = 0; attempt < 9; ++attempt) {
        signal_wait_blocked = attempt == 8;
        std::memset(tls.base, 0, tls.size);
#endif
    std::thread sender([&] {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        auto& entered = *reinterpret_cast<std::uint64_t*>(tls.base);
        while (std::atomic_ref{entered}.load(std::memory_order_acquire) == 0) {
            CHECK(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
#ifdef LUMEN_GEN4_DIRECT_FEX
        CHECK(pthread_kill(std::bit_cast<pthread_t>(host_thread), SIGUSR1) == 0);
        std::atomic_ref{*reinterpret_cast<std::uint64_t*>(tls.base + 24)}.store(
            1, std::memory_order_release);
#else
        CHECK(Fex::SendGuestOrbisSignal(host_thread, SIGUSR1, 30, signal_callback) == 0);
#endif
    });
    const auto signalResult = run(signalCode);
    sender.join();
    CHECK(signalResult.Gpr[0] == 0x1234567 && signalResult.Gpr[12] == 0xfedcba9876543210ULL);
    CHECK(*reinterpret_cast<std::uint64_t*>(tls.base + 8) == 30);
#ifdef LUMEN_GEN4_DIRECT_FEX
    CHECK(*reinterpret_cast<std::uint64_t*>(tls.base + 16) == 0);
#else
    CHECK(*reinterpret_cast<std::uint64_t*>(tls.base + 16) == 0xfedcba9876543210ULL);
#endif
#ifdef LUMEN_GEN4_DIRECT_FEX
    }
    signal_wait_blocked = false;
    CHECK(pthread_sigmask(SIG_SETMASK, &original_mask, nullptr) == 0);
    std::puts("signal-boundary=PASS empty-polls arrival-race host-blocked-unblocked delivery-return");
#endif
    CHECK(sigaction(SIGUSR1, &old_signal_action, nullptr) == 0);
    CHECK(std::holds_alternative<bool>(engine->Shutdown()));
#if defined(LUMEN_GEN4_DIRECT_FEX) && defined(__APPLE__)
    std::puts("Gen4GuestRuntimeTest: PASS direct-fex Darwin registry=65535 hle-gp=7 hle-simd=1 nested=1 callback-gp=7 mixed-callback=2 xmm-bounds=1 tls=1 flags=1 invalidation=1 signal-hle-boundary=1; signal-tight-loop=unsupported");
#elif defined(LUMEN_GEN4_DIRECT_FEX)
    std::puts("Gen4GuestRuntimeTest: PASS direct-fex registry=65535 raw-acquire=1 shared-lifetime=1 hle-gp=7 hle-simd=1 nested=1 callback-gp=7 callback-gp8-rejected=1 tls=1 flags=1 invalidation=1 signal-hle-boundary=1 signal-context=1; signal-tight-loop=unsupported");
#else
    std::puts("Gen4GuestRuntimeTest: PASS registry=65535 raw-acquire=1 shared-lifetime=1 hle-gp=7 hle-simd=1 nested=1 callback-gp=7 mixed-callback=2 xmm-bounds=1 tls=1 flags=1 invalidation=1 wait-publication=1 stale-output-denied=1 delegated-publication=1 signal-tight-loop=1 signal-context=1");
#endif
}
