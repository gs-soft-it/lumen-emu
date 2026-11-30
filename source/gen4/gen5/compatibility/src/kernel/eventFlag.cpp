#include "kernel/eventFlag.h"
#include "kernel/eventFlagState.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "loader/guestHostWait.h"
#if defined(LUMEN_PS5_FEXCORE)
#include "loader/guestExecution.h"
#include "loader/guestMutationScope.h"
#endif

namespace Libs::LibKernel {
void KernelDispatchPendingSignalForCurrentThread();
}

namespace Libs::LibKernel::EventFlag {

LIB_NAME("libkernel", "libkernel");

class KernelEventFlagPrivate {
public:
	using Result = EventFlagWaitQueue::Result;
	using ClearMode = EventFlagWaitQueue::ClearMode;
	using WaitMode = EventFlagWaitQueue::WaitMode;

	KernelEventFlagPrivate(const std::string& name, bool single, bool fifo, uint64_t bits)
	    : m_name(name), m_single_thread(single), m_fifo(fifo), m_bits(bits) {}
	virtual ~KernelEventFlagPrivate();

	KYTY_CLASS_NO_COPY(KernelEventFlagPrivate);

	void   Close();
	bool   Set(uint64_t bits);
	bool   Clear(uint64_t bits);
	bool   Cancel(uint64_t bits, int* num_waiting_threads);
	Result Wait(uint64_t bits, WaitMode wait_mode, ClearMode clear_mode, uint64_t* result,
	            uint32_t* ptr_micros, bool* result_written = nullptr,
	            bool* timeout_written = nullptr);

	Result Poll(uint64_t bits, WaitMode wait_mode, ClearMode clear_mode, uint64_t* result) {
		uint32_t micros = 0;
		return Wait(bits, wait_mode, clear_mode, result, &micros);
	}

private:
	enum class Status { Set, Canceled, Deleted };
	void YieldNative();

	Common::Mutex   m_mutex;
	Common::CondVar m_cond_var;
	Status          m_status          = Status::Set;
	int             m_waiting_threads = 0;
	std::string     m_name;
	bool            m_single_thread = false;
	bool            m_fifo;
	EventFlagWaitQueue m_waiters;
	uint64_t        m_bits          = 0;
};

namespace {

EventFlagRegistry g_event_flags;

struct NativeUnlockScope {
	explicit NativeUnlockScope(Common::Mutex& mutex): mutex(mutex) { mutex.Unlock(); }
	~NativeUnlockScope() { mutex.Lock(); }
	Common::Mutex& mutex;
};

struct NativeWaiterRegistration {
	explicit NativeWaiterRegistration(int& count): count(count) { ++count; }
	~NativeWaiterRegistration() { --count; }
	int& count;
};

struct EventFlagWaitMode {
	KernelEventFlagPrivate::WaitMode  wait  = KernelEventFlagPrivate::WaitMode::And;
	KernelEventFlagPrivate::ClearMode clear = KernelEventFlagPrivate::ClearMode::None;
};

EventFlagWaitMode DecodeEventFlagWaitMode(uint32_t wait_mode) {
	EventFlagWaitMode mode;

	switch (wait_mode & 0xfu) {
		case 0x01: mode.wait = KernelEventFlagPrivate::WaitMode::And; break;
		case 0x02: mode.wait = KernelEventFlagPrivate::WaitMode::Or; break;
		default: EXIT("unknown mode: %u\n", wait_mode);
	}

	switch (wait_mode & 0xf0u) {
		case 0x00: mode.clear = KernelEventFlagPrivate::ClearMode::None; break;
		case 0x10: mode.clear = KernelEventFlagPrivate::ClearMode::All; break;
		case 0x20: mode.clear = KernelEventFlagPrivate::ClearMode::Bits; break;
		default: EXIT("unknown mode: %u\n", wait_mode);
	}

	return mode;
}

} // namespace

KernelEventFlagPrivate::~KernelEventFlagPrivate() {
	Close();
}

void KernelEventFlagPrivate::YieldNative() {
	// The public API retains an owner, and its inputs/output snapshots are
	// native owned. No object mutex may cross barrier readmission.
	NativeUnlockScope unlock(m_mutex);
	{
		Loader::GuestExecution::GuestHostWaitScope wait;
		Common::Thread::SleepMicro(10);
	}
}

void KernelEventFlagPrivate::Close() {
	Common::LockGuard lock(m_mutex);
	if (m_status == Status::Deleted) return;

	while (m_status == Status::Canceled) {
		YieldNative();
	}

	m_status = Status::Deleted;
	m_waiters.Interrupt(Result::Deleted, m_bits);

	m_cond_var.SignalAll();

	while (m_waiting_threads > 0) {
		YieldNative();
	}
}

KernelEventFlagPrivate::Result KernelEventFlagPrivate::Wait(uint64_t bits, WaitMode wait_mode,
                                                            ClearMode clear_mode, uint64_t* result,
                                                            uint32_t* ptr_micros,
                                                            bool* result_written,
                                                            bool* timeout_written) {
	Common::LockGuard lock(m_mutex);
	if (result_written != nullptr) *result_written = false;
	if (timeout_written != nullptr) *timeout_written = false;

	const bool infinitely = ptr_micros == nullptr;
	const uint32_t micros = infinitely ? 0 : *ptr_micros;
	uint64_t elapsed = 0;

	if (m_status == Status::Deleted) return Result::Deleted;
	if (m_single_thread && m_waiters.HasPending()) return Result::AlreadyWaiting;

	EventFlagWaitQueue::Request operation {bits, wait_mode, clear_mode};
	auto finish = [&](Result outcome, uint64_t pattern) {
		if (result != nullptr) {
			*result = pattern;
			if (result_written != nullptr) *result_written = true;
		}
		if (ptr_micros != nullptr) {
			*ptr_micros = elapsed >= micros ? 0 : static_cast<uint32_t>(micros - elapsed);
			if (timeout_written != nullptr) *timeout_written = true;
		}
		return outcome;
	};
	if (m_status == Status::Canceled) return finish(Result::Canceled, m_bits);
	if (operation.TryConsume(m_bits)) return finish(Result::Ok, operation.snapshot);
	if (!infinitely && micros == 0) return finish(Result::TimedOut, m_bits);
	Common::Timer timer;
	if (!infinitely) timer.Start();
	int priority = 700;
	if (!m_fifo && PthreadSelfOrNull() != nullptr) PthreadGetprio(PthreadSelfOrNull(), &priority);
	EventFlagWaitQueue::Registration registration(m_waiters, operation, priority);
	while (!operation.complete) {
		if (!infinitely && elapsed >= micros) return finish(Result::TimedOut, m_bits);

#if defined(LUMEN_PS5_FEXCORE)
		bool timed_out = false;
#endif
		{
		NativeWaiterRegistration native_wait(m_waiting_threads);
#if defined(LUMEN_PS5_FEXCORE)
		// The waiter count pins this native object through wake and readmission.
		// Guest outputs/timeout are staged by the public API; neither its local
		// lock nor borrowed guest memory crosses this native-only wait.
		{
			NativeUnlockScope unlock(m_mutex);
			Loader::GuestExecution::GuestHostWaitScope wait;
			Common::LockGuard native_wait_lock(m_mutex);
			// A producer may already have completed this request while the lock was released.
			if (!operation.complete) {
				constexpr uint32_t poll_micros = 10000;
				timed_out = !m_cond_var.WaitFor(&m_mutex, infinitely ? poll_micros : micros - elapsed);
			}
		} // Native lock, then EndWait, then relock the caller's mutex.
#else
		if (infinitely) {
			m_cond_var.Wait(&m_mutex);
		} else {
			m_cond_var.WaitFor(&m_mutex, micros - elapsed);
		}
#endif
		} // Unregister while holding the mutex, including exception unwinding.

		if (!infinitely) elapsed = static_cast<uint64_t>(timer.GetTimeS() * 1000000.0);

#if defined(LUMEN_PS5_FEXCORE)
		if (!operation.complete && infinitely && timed_out) {
			// Baseline CondVar::Wait polls signals only after its 10ms timeout;
			// WaitFor does not. Preserve that behavior after readmission only.
			// A signal callback can exit/throw or Cancel/Delete this same flag.
			// The operation owner keeps it alive, but no native waiter or mutex
			// may be retained across that callback. Relock before unwinding.
			NativeUnlockScope unlock(m_mutex);
			LibKernel::KernelDispatchPendingSignalForCurrentThread();
		}
#endif
	}

	return finish(operation.result, operation.snapshot);
}

bool KernelEventFlagPrivate::Set(uint64_t bits) {
	Common::LockGuard lock(m_mutex);
	while (m_status == Status::Canceled) {
		YieldNative();
	}
	if (m_status == Status::Deleted) return false;

	m_bits |= bits;
	if (m_waiters.Satisfy(m_bits)) m_cond_var.SignalAll();
	return true;
}

bool KernelEventFlagPrivate::Clear(uint64_t bits) {
	Common::LockGuard lock(m_mutex);
	while (m_status == Status::Canceled) {
		YieldNative();
	}
	if (m_status == Status::Deleted) return false;

	m_bits &= bits;
	return true;
}

bool KernelEventFlagPrivate::Cancel(uint64_t bits, int* num_waiting_threads) {
	Common::LockGuard lock(m_mutex);
	while (m_status == Status::Canceled) {
		YieldNative();
	}
	if (m_status == Status::Deleted) return false;

	m_status = Status::Canceled;
	m_bits = bits;
	const int canceled = m_waiters.Interrupt(Result::Canceled, bits);
	if (num_waiting_threads != nullptr) *num_waiting_threads = canceled;

	m_cond_var.SignalAll();

	while (m_waiting_threads > 0) {
		YieldNative();
	}

	m_status = Status::Set;
	return true;
}

int KYTY_SYSV_ABI KernelCreateEventFlag(KernelEventFlag* ef, const char* name, uint32_t attr,
                                        uint64_t init_pattern, const void* param) {
	PRINT_NAME();

	if (ef == nullptr || name == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	if (param != nullptr || (attr & ~0x33u) != 0) {
		return KERNEL_ERROR_EINVAL;
	}

	bool single = true;
	bool fifo   = true;

	switch (attr & 0x0fu) {
		case 0x00:
		case 0x01: fifo = true; break;
		case 0x02: fifo = false; break;
		default: return KERNEL_ERROR_EINVAL;
	}

	switch (attr & 0xf0u) {
		case 0x00:
		case 0x10: single = true; break;
		case 0x20: single = false; break;
		default: return KERNEL_ERROR_EINVAL;
	}

	*ef = g_event_flags.Add(std::make_shared<KernelEventFlagPrivate>(name, single, fifo, init_pattern));

	LOGF("\tEventFlag create: %s\n", name);

	return OK;
}

int KYTY_SYSV_ABI KernelDeleteEventFlag(KernelEventFlag ef) {
	PRINT_NAME();

	auto owner = g_event_flags.Remove(ef);
	if (!owner) return KERNEL_ERROR_ESRCH;

	owner->Close();

	return OK;
}

int KYTY_SYSV_ABI KernelWaitEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode,
                                      uint64_t* result_pat, KernelUseconds* timeout) {
	PRINT_NAME();

	auto owner = g_event_flags.Pin(ef);
	if (!owner) {
		return KERNEL_ERROR_ESRCH;
	}

	if (bit_pattern == 0) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto mode   = DecodeEventFlagWaitMode(wait_mode);
#if defined(LUMEN_PS5_FEXCORE)
	LumenAndroidFexCoreGuestStateV1 state {};
	const bool guest_output = Loader::GuestExecution::CaptureCurrentGuestState(&state);
	uint64_t native_result = 0;
	KernelUseconds native_timeout = 0;
	if (guest_output) {
		if ((result_pat != nullptr &&
		     !Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(result_pat), sizeof(*result_pat),
		                               Common::VirtualMemory::Mode::Write)) ||
		    (timeout != nullptr &&
		     (!Memory::ReadGuestMemory(nullptr, reinterpret_cast<uint64_t>(timeout),
		                               &native_timeout, sizeof(native_timeout)) ||
		      !Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(timeout), sizeof(*timeout),
		                                Common::VirtualMemory::Mode::Write)))) {
			return KERNEL_ERROR_EFAULT;
		}
	} else if (timeout != nullptr) {
		native_timeout = *timeout;
	}
	bool result_written = false;
	bool timeout_written = false;
	const auto result = owner->Wait(bit_pattern, mode.wait, mode.clear,
	    result_pat != nullptr ? &native_result : nullptr,
	    timeout != nullptr ? &native_timeout : nullptr, &result_written, &timeout_written);
	if (guest_output && (result_written || timeout_written)) {
		Loader::GuestExecution::GuestMutationScope epoch(
		    Loader::GuestExecution::GuestMutationScope::Admission::FreshScalarEntry);
		// Revocation while asleep must fail before either guest output is changed.
		if ((result_written && !Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(result_pat),
		        sizeof(*result_pat), Common::VirtualMemory::Mode::Write)) ||
		    (timeout_written && !Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(timeout),
		        sizeof(*timeout), Common::VirtualMemory::Mode::Write)) ||
		    (result_written && !Memory::WriteGuestMemory(nullptr,
		        reinterpret_cast<uint64_t>(result_pat), &native_result, sizeof(native_result))) ||
		    (timeout_written && !Memory::WriteGuestMemory(nullptr,
		        reinterpret_cast<uint64_t>(timeout), &native_timeout, sizeof(native_timeout)))) {
			return KERNEL_ERROR_EFAULT;
		}
	} else if (!guest_output) {
		if (result_written) *result_pat = native_result;
		if (timeout_written) *timeout = native_timeout;
	}
#else
	auto       result = owner->Wait(bit_pattern, mode.wait, mode.clear, result_pat, timeout);
#endif

	int ret = OK;

	switch (result) {
		case KernelEventFlagPrivate::Result::Ok: ret = OK; break;
		case KernelEventFlagPrivate::Result::AlreadyWaiting: ret = KERNEL_ERROR_EPERM; break;
		case KernelEventFlagPrivate::Result::TimedOut: ret = KERNEL_ERROR_ETIMEDOUT; break;
		case KernelEventFlagPrivate::Result::Canceled: ret = KERNEL_ERROR_ECANCELED; break;
		case KernelEventFlagPrivate::Result::Deleted: ret = KERNEL_ERROR_EACCES; break;
	}

	return ret;
}

int KYTY_SYSV_ABI KernelPollEventFlag(KernelEventFlag ef, uint64_t bit_pattern, uint32_t wait_mode,
                                      uint64_t* result_pat) {
	PRINT_NAME();

	auto owner = g_event_flags.Pin(ef);
	if (!owner) {
		return KERNEL_ERROR_ESRCH;
	}

	if (bit_pattern == 0) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto mode   = DecodeEventFlagWaitMode(wait_mode);
	auto       result = owner->Poll(bit_pattern, mode.wait, mode.clear, result_pat);

	int ret = OK;

	switch (result) {
		case KernelEventFlagPrivate::Result::Ok: ret = OK; break;
		case KernelEventFlagPrivate::Result::AlreadyWaiting: ret = KERNEL_ERROR_EPERM; break;
		case KernelEventFlagPrivate::Result::TimedOut:
		case KernelEventFlagPrivate::Result::Canceled:
		case KernelEventFlagPrivate::Result::Deleted: ret = KERNEL_ERROR_EBUSY; break;
	}

	return ret;
}

int KYTY_SYSV_ABI KernelSetEventFlag(KernelEventFlag ef, uint64_t bit_pattern) {
	PRINT_NAME();

	auto owner = g_event_flags.Pin(ef);
	if (!owner) {
		return KERNEL_ERROR_ESRCH;
	}

	return owner->Set(bit_pattern) ? OK : KERNEL_ERROR_ESRCH;
}

int KYTY_SYSV_ABI KernelClearEventFlag(KernelEventFlag ef, uint64_t bit_pattern) {
	PRINT_NAME();

	auto owner = g_event_flags.Pin(ef);
	if (!owner) {
		return KERNEL_ERROR_ESRCH;
	}

	return owner->Clear(bit_pattern) ? OK : KERNEL_ERROR_ESRCH;
}

int KYTY_SYSV_ABI KernelCancelEventFlag(KernelEventFlag ef, uint64_t set_pattern,
                                        int* num_wait_threads) {
	PRINT_NAME();

	auto owner = g_event_flags.Pin(ef);
	if (!owner) {
		return KERNEL_ERROR_ESRCH;
	}

#if defined(LUMEN_PS5_FEXCORE)
	LumenAndroidFexCoreGuestStateV1 state {};
	const bool guest_output = Loader::GuestExecution::CaptureCurrentGuestState(&state);
	if (guest_output && num_wait_threads != nullptr &&
	    !Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(num_wait_threads),
	        sizeof(*num_wait_threads), Common::VirtualMemory::Mode::Write)) {
		return KERNEL_ERROR_EFAULT;
	}
	int native_waiters = 0;
	if (!owner->Cancel(set_pattern, num_wait_threads != nullptr ? &native_waiters : nullptr))
		return KERNEL_ERROR_ESRCH;
	if (num_wait_threads != nullptr) {
		if (guest_output) {
			Loader::GuestExecution::GuestMutationScope epoch(
			    Loader::GuestExecution::GuestMutationScope::Admission::FreshScalarEntry);
			if (!Memory::QueryGuestAccess(reinterpret_cast<uint64_t>(num_wait_threads),
			        sizeof(*num_wait_threads), Common::VirtualMemory::Mode::Write) ||
			    !Memory::WriteGuestMemory(nullptr, reinterpret_cast<uint64_t>(num_wait_threads),
			                              &native_waiters, sizeof(native_waiters)))
				return KERNEL_ERROR_EFAULT;
		} else {
			*num_wait_threads = native_waiters;
		}
	}
#else
	if (!owner->Cancel(set_pattern, num_wait_threads)) return KERNEL_ERROR_ESRCH;
#endif

	return OK;
}

} // namespace Libs::LibKernel::EventFlag
