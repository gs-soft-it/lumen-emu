// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include "common/assert.h"
#include "kernel/eventFlag.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace Libs::LibKernel::EventFlag {

// Handles stay unique across delete/create. Each admitted operation owns the
// flag until it has delivered its result, including while the caller sleeps.
class EventFlagRegistry {
public:
	using Owner = std::shared_ptr<KernelEventFlagPrivate>;

	KernelEventFlag Add(Owner owner) {
		std::lock_guard lock(mutex);
		if (next == std::numeric_limits<uintptr_t>::max()) EXIT("event flag handle space exhausted\n");
		const auto handle = reinterpret_cast<KernelEventFlag>(next++);
		flags.emplace(handle, std::move(owner));
		return handle;
	}

	Owner Pin(KernelEventFlag handle) {
		std::lock_guard lock(mutex);
		const auto it = flags.find(handle);
		return it == flags.end() ? Owner {} : it->second;
	}

	Owner Remove(KernelEventFlag handle) {
		std::lock_guard lock(mutex);
		auto removed = flags.extract(handle);
		return removed.empty() ? Owner {} : std::move(removed.mapped());
	}

private:
	std::mutex mutex;
	std::unordered_map<KernelEventFlag, Owner> flags;
	uintptr_t next = 1;
};

// The caller holds the event flag mutex for every queue and pattern operation.
class EventFlagWaitQueue {
public:
	enum class Result { Ok, AlreadyWaiting, TimedOut, Canceled, Deleted };
	enum class ClearMode { None, All, Bits };
	enum class WaitMode { And, Or };

	struct Request {
		uint64_t  mask;
		WaitMode  mode;
		ClearMode clear;
		bool      complete = false;
		Result    result = Result::Ok;
		uint64_t  snapshot = 0;

		bool TryConsume(uint64_t& pattern) {
			const auto matching = pattern & mask;
			if (complete || (mode == WaitMode::And ? matching != mask : matching == 0))
				return false;
			complete = true;
			snapshot = pattern;
			if (clear == ClearMode::All) pattern = 0;
			if (clear == ClearMode::Bits) pattern &= ~mask;
			return true;
		}
	};

	class Registration {
	public:
		Registration(EventFlagWaitQueue& queue, Request& request, int priority)
		    : queue(queue), request(request), priority(priority) {
			auto** position = &queue.first;
			while (*position && (*position)->priority <= priority) position = &(*position)->next;
			next = *position;
			*position = this;
		}
		~Registration() {
			auto** position = &queue.first;
			while (*position != this) position = &(*position)->next;
			*position = next;
		}
		Registration(const Registration&) = delete;
		Registration& operator=(const Registration&) = delete;

	private:
		friend class EventFlagWaitQueue;
		EventFlagWaitQueue& queue;
		Request& request;
		int priority;
		Registration* next = nullptr;
	};

	bool HasPending() const {
		for (auto* entry = first; entry; entry = entry->next) {
			if (!entry->request.complete) return true;
		}
		return false;
	}

	bool Satisfy(uint64_t& pattern) {
		bool changed = false;
		for (auto* entry = first; entry; entry = entry->next) {
			if (entry->request.TryConsume(pattern)) changed = true;
		}
		return changed;
	}

	int Interrupt(Result result, uint64_t pattern) {
		int count = 0;
		for (auto* entry = first; entry; entry = entry->next) {
			auto& request = entry->request;
			if (!request.complete) {
				request.complete = true;
				request.result = result;
				request.snapshot = pattern;
				++count;
			}
		}
		return count;
	}

private:
	Registration* first = nullptr;
};

} // namespace Libs::LibKernel::EventFlag
