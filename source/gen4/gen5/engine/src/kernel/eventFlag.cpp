#include "kernel/eventFlag.h"
#include "kernel/eventFlagState.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/timer.h"
#include "libs/errno.h"
#include "libs/libs.h"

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
	void Close();

	KYTY_CLASS_NO_COPY(KernelEventFlagPrivate);

	bool   Set(uint64_t bits);
	bool   Clear(uint64_t bits);
	bool   Cancel(uint64_t bits, int* num_waiting_threads);
	Result Wait(uint64_t bits, WaitMode wait_mode, ClearMode clear_mode, uint64_t* result,
	            uint32_t* ptr_micros);

	Result Poll(uint64_t bits, WaitMode wait_mode, ClearMode clear_mode, uint64_t* result) {
		uint32_t micros = 0;
		return Wait(bits, wait_mode, clear_mode, result, &micros);
	}

private:
	enum class Status { Set, Deleted };

	Common::Mutex   m_mutex;
	Common::CondVar m_cond_var;
	Status          m_status          = Status::Set;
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

void KernelEventFlagPrivate::Close() {
	Common::LockGuard lock(m_mutex);
	m_status = Status::Deleted;
	if (m_waiters.Interrupt(Result::Deleted, m_bits) != 0) m_cond_var.SignalAll();
}

KernelEventFlagPrivate::Result KernelEventFlagPrivate::Wait(uint64_t bits, WaitMode wait_mode,
                                                            ClearMode clear_mode, uint64_t* result,
                                                            uint32_t* ptr_micros) {
	Common::LockGuard lock(m_mutex);

	const bool infinitely = ptr_micros == nullptr;
	const uint32_t micros = infinitely ? 0 : *ptr_micros;
	uint64_t elapsed = 0;

	EventFlagWaitQueue::Request operation {bits, wait_mode, clear_mode};
	auto finish = [&](Result outcome, uint64_t pattern) {
		if (result != nullptr) *result = pattern;
		if (ptr_micros != nullptr) {
			*ptr_micros = elapsed >= micros ? 0 : static_cast<uint32_t>(micros - elapsed);
		}
		return outcome;
	};
	if (m_status == Status::Deleted) return finish(Result::Deleted, m_bits);
	if (m_single_thread && m_waiters.HasPending()) return Result::AlreadyWaiting;
	if (operation.TryConsume(m_bits)) return finish(Result::Ok, operation.snapshot);
	if (!infinitely && micros == 0) return finish(Result::TimedOut, m_bits);

	Common::Timer timer;
	if (!infinitely) timer.Start();
	int priority = 700;
	if (!m_fifo && PthreadSelfOrNull() != nullptr) PthreadGetprio(PthreadSelfOrNull(), &priority);
	EventFlagWaitQueue::Registration registration(m_waiters, operation, priority);
	while (!operation.complete) {
		if (!infinitely && elapsed >= micros) return finish(Result::TimedOut, m_bits);
		constexpr uint32_t signal_poll_us = 10000;
		const bool notified = m_cond_var.WaitFor(&m_mutex, infinitely ? signal_poll_us : micros - elapsed);
		if (infinitely && !notified && !operation.complete) {
			// The public caller retains the flag while a guest handler can cancel or delete it.
			NativeUnlockScope unlock(m_mutex);
			LibKernel::KernelDispatchPendingSignalForCurrentThread();
		}
		if (!infinitely) elapsed = static_cast<uint64_t>(timer.GetTimeS() * 1000000.0);
	}
	return finish(operation.result, operation.snapshot);
}

bool KernelEventFlagPrivate::Set(uint64_t bits) {
	Common::LockGuard lock(m_mutex);

	if (m_status == Status::Deleted) return false;

	m_bits |= bits;
	if (m_waiters.Satisfy(m_bits)) m_cond_var.SignalAll();
	return true;
}

bool KernelEventFlagPrivate::Clear(uint64_t bits) {
	Common::LockGuard lock(m_mutex);

	if (m_status == Status::Deleted) return false;

	m_bits &= bits;
	return true;
}

bool KernelEventFlagPrivate::Cancel(uint64_t bits, int* num_waiting_threads) {
	Common::LockGuard lock(m_mutex);

	if (m_status == Status::Deleted) return false;

	m_bits = bits;
	const int canceled = m_waiters.Interrupt(Result::Canceled, bits);
	if (num_waiting_threads != nullptr) *num_waiting_threads = canceled;

	if (canceled != 0) m_cond_var.SignalAll();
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
	auto       result = owner->Wait(bit_pattern, mode.wait, mode.clear, result_pat, timeout);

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

	return owner->Cancel(set_pattern, num_wait_threads) ? OK : KERNEL_ERROR_ESRCH;
}

} // namespace Libs::LibKernel::EventFlag
