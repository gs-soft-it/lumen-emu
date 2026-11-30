// SPDX-License-Identifier: MIT
#pragma once

#include "../guest_cpu/guest_cpu.h"
#include "../guest_cpu/hle_call_adapter.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <variant>

#ifndef _WIN32
#include <signal.h>
#endif

namespace Core::Fex {

// Host-only control transfer. Dispatch catches it before returning through the
// translator ABI; native pthread teardown occurs only after Run has finished.
struct GuestThreadExit final {};

enum class EngineStage {
  Request,
  Config,
  Context,
  Mapping,
  Thread,
  Execute,
  Bridge,
  Invalidate,
  Teardown,
};

struct EngineFailure final {
  EngineStage Stage;
  int Error;
#if defined(__ANDROID__) && defined(LUMEN_GEN4_DIRECT_FEX)
  std::uint64_t FailedHleOperation{};
#elif !defined(LUMEN_GEN4_DIRECT_FEX)
  std::uint32_t RuntimeCode{};
  std::uint64_t Rip{}, Rsp{}, FaultAddress{};
  std::uint32_t FaultSignal{};
#endif
};

template <typename T>
using EngineResult = std::variant<T, EngineFailure>;

class GuestBridge {
public:
  virtual ~GuestBridge() = default;

  virtual EngineResult<bool> Invoke(GuestCpu::HleCallFrame& frame) = 0;
  virtual std::optional<GuestExecutionRange> QueryExecutableRange(std::uintptr_t) {
    return std::nullopt;
  }
  virtual bool QueryMemoryAccess(std::uintptr_t, std::size_t, bool) { return false; }
};

struct GuestRunResult final {
  bool Gpr {};
  bool Rflags {};
  bool Xmm {};
  bool Bridge {};
  bool Threads {};
  bool Tls {};
  bool Unaligned {};
  bool Invalidation {};
};

#ifndef _WIN32
bool HandleGuestSignal(int signal, siginfo_t* info, void* rawContext) noexcept;
// Queue Orbis guest exception handler for deferred FEX delivery (ARM64 host).
// orbis_sig is the Orbis signal number (e.g. 30 / SIGUSR1). guest_handler is the
// guest VA from Libraries::Kernel::Handlers. Actual run is HandleCallback at HLE
// boundary — mirrors desktop Windows APC ExceptionHandler without host inject.
// Native caller: enqueue before interrupting the target, then arm an exact
// translated block boundary. Returns -1 when this thread has no active Run.
#if defined(LUMEN_GEN4_DIRECT_FEX)
bool DeliverGuestOrbisSignal(int orbis_sig, siginfo_t* info, void* rawContext,
                            std::uintptr_t guest_handler, bool siginfo_arguments = false,
                            std::uintptr_t work_rsp = 0) noexcept;

// Best-effort fatal-fault diagnostic for the active direct FEX thread.
// FEX can return the spilled RIP if it cannot map this PC to the current block.
bool LumenHostQueryGuestRipFromHostPc(std::uintptr_t host_pc, std::uint64_t* guest_rip) noexcept;
#else
int SendGuestOrbisSignal(std::uintptr_t host_thread, int native_signal, int orbis_signal,
                        std::uintptr_t guest_handler) noexcept;
bool DeliverGuestOrbisSignal(int orbis_sig, siginfo_t* info, void* rawContext,
                             std::uintptr_t guest_handler) noexcept;

#endif

// Async-signal-safe best-effort query of the current guest RIP and syscall number
// (RAX) from the active FEX thread context. Writes nothing and returns false if no
// FEX thread is active on the current host thread. Designed for use inside a SIGSYS
// signal handler — touches only thread-local pointer state and frame registers.
bool LumenHostQueryGuestRipSyscall(uint64_t* out_rip, uint64_t* out_syscall) noexcept;

// Deliver any Orbis guest signal queued by DeliverGuestOrbisSignal for the
// current thread, running its handler via nested HandleCallback at this safe HLE
// point. No-op when nothing is pending or no FEX guest thread is active. Blocking
// HLE waits (semaphore/cond) call this between wait chunks so stop-the-world
// signals (e.g. Unity GC, signal 30) reach threads parked in a host futex that
// would otherwise swallow the interrupting EINTR inside libstdc++.
void FlushPendingGuestOrbisSignal();
#endif

class GuestEngine final {
public:
  class Thread;

  static EngineResult<std::unique_ptr<GuestEngine>> Create(GuestBridge& bridge);

  GuestEngine(const GuestEngine&) = delete;
  GuestEngine& operator=(const GuestEngine&) = delete;
  ~GuestEngine();

  EngineResult<GuestRunResult> RunControlledHarness();
  EngineResult<Thread*> CreateThread(const GuestExecutionRequest& request);
  EngineResult<GuestExecutionState> Run(Thread& thread);
  EngineResult<GuestExecutionState> CallGuest(std::uintptr_t rip,
      std::span<const std::uint64_t> arguments
#if !defined(LUMEN_GEN4_DIRECT_FEX) || defined(__APPLE__)
      , std::span<const std::array<std::uint64_t, 2>> xmm = {}
#endif
      );
  EngineResult<bool> Invalidate(Thread& thread, std::uintptr_t begin, std::size_t size);
  EngineResult<bool> DestroyThread(Thread*& thread);
  EngineResult<bool> Shutdown();
  std::uintptr_t ReturnAddress() const;
  GuestExecutionRange ReturnRange() const;
  GuestExecutionRange CallbackReturnRange() const;

private:
  class Impl;

  explicit GuestEngine(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> ImplState;
};

} // namespace Core::Fex
