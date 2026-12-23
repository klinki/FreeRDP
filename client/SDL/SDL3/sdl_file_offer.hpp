/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// The format-data response PDU has no request ID. Keep the slot occupied
// across clipboard changes so an old reply is never used for a newer offer.
class SdlFileOffer
{
  public:
	using Clock = std::chrono::steady_clock;

	/* A reply that never arrives must not block the clipboard for the rest of the
	 * session. After this long the slot is treated as free again; a reply that still
	 * arrives later is then dropped or, at worst, fails to parse as a file list. */
	static constexpr std::chrono::seconds lateReplyLimit{ 30 };

	void replace(std::uint32_t format = 0)
	{
		++_generation;
		_format = format;
		_ready = false;
		_data.clear();
	}

	void disconnect()
	{
		replace();
		_pending.reset();
		_lateSince.reset();
	}

	[[nodiscard]] bool pending() const
	{
		return _pending.has_value();
	}
	[[nodiscard]] bool waiting() const
	{
		return _format && !_ready;
	}
	[[nodiscard]] const std::vector<std::uint8_t>& data() const
	{
		return _data;
	}
	/* Identifies the current remote offer; changes with every server format list. */
	[[nodiscard]] std::uint64_t generation() const
	{
		return _generation;
	}

	[[nodiscard]] std::uint32_t start()
	{
		if (pending() || !waiting())
			return 0;
		_pending = _generation;
		return _format;
	}

	void finish(const std::uint8_t* data, std::size_t size)
	{
		if (!_pending)
			return;
		const bool current = *_pending == _generation;
		_pending.reset();
		if (!current)
			return;

		// 16 MiB accommodates tens of thousands of Windows file
		// descriptors. Do not retain arbitrary sized channel payloads.
		constexpr std::size_t limit = 16 * 1024 * 1024;
		_data.clear();
		if (data && size && size <= limit)
			_data.assign(data, data + size);
		_ready = true;
	}

	/* A synchronous request timed out before its reply arrived. */
	void expectLateReply(Clock::time_point now)
	{
		_lateSince = now;
	}

	/* Whether a timed-out reply still occupies the wire slot. Expires the wait. */
	[[nodiscard]] bool lateReplyOutstanding(Clock::time_point now)
	{
		if (_lateSince && (now - *_lateSince >= lateReplyLimit))
			_lateSince.reset();
		return _lateSince.has_value();
	}

	/* Time until an outstanding late reply stops occupying the slot. */
	[[nodiscard]] Clock::duration lateReplyRemaining(Clock::time_point now) const
	{
		if (!_lateSince)
			return Clock::duration::zero();
		const auto elapsed = now - *_lateSince;
		return (elapsed >= lateReplyLimit) ? Clock::duration::zero() : lateReplyLimit - elapsed;
	}

	/* The awaited late reply arrived and was drained. */
	void lateReplyArrived()
	{
		_lateSince.reset();
	}

  private:
	std::uint64_t _generation = 0;
	std::uint32_t _format = 0;
	bool _ready = false;
	std::optional<std::uint64_t> _pending;
	std::optional<Clock::time_point> _lateSince;
	std::vector<std::uint8_t> _data;
};
