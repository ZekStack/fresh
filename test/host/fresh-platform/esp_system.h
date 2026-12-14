#pragma once
#include <atomic>
#include <cstdint>
inline uint32_t esp_random() {
	static std::atomic<uint32_t> seed{123};
	// FreshMakeId consumes eight low bytes. An unmixed counter repeats
	// every 32 IDs, before a large restore can stage its replacement models.
	const uint32_t value = seed.fetch_add(0x9e3779b9u);
	return value ^ (value >> 16);
}
