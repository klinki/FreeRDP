/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

// The format-data response PDU has no request ID. Keep the slot occupied
// across clipboard changes so an old reply is never used for a newer offer.
class SdlFileOffer
{
  public:
	using Clock = std::chrono::steady_clock;

	/* A reply that never arrives must not block the clipboard for the rest of the
	 * session. After this long the slot is treated as free again. A reply that arrives even
	 * later is dropped, unless it is taken for the one to a newer request: replies carry
	 * nothing that tells which request they belong to. */
	static constexpr std::chrono::seconds lateReplyLimit{ 30 };

	/* The same for the file list itself. Windows reads every copied folder before it
	 * answers, which can take long. */
	static constexpr std::chrono::seconds replyLimit{ 120 };

	/* Windows refuses the request while another program has its clipboard open, which is
	 * common right after a copy. Each retry waits twice as long as the one before. */
	static constexpr unsigned refusalRetries = 4;
	static constexpr std::chrono::milliseconds refusalDelay{ 250 };

	void replace(std::uint32_t format = 0)
	{
		++_generation;
		_format = format;
		_ready = false;
		_refusals = 0;
		_retryAt.reset();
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
	/* The running request belongs to an older offer. */
	[[nodiscard]] bool superseded() const
	{
		return _pending && (*_pending != _generation);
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

	[[nodiscard]] std::uint32_t start(Clock::time_point now)
	{
		if (pending() || !waiting())
			return 0;
		_pending = _generation;
		_askedAt = now;
		return _format;
	}

	/* Time until a running request counts as unanswered. */
	[[nodiscard]] Clock::duration replyRemaining(Clock::time_point now) const
	{
		if (!_pending || (now - _askedAt >= replyLimit))
			return Clock::duration::zero();
		return replyLimit - (now - _askedAt);
	}

	/* Gives up a request the server did not answer in time, and with it the offer it
	 * belongs to. Returns whether there was one. */
	[[nodiscard]] bool expire(Clock::time_point now)
	{
		if (!_pending || (now - _askedAt < replyLimit))
			return false;
		finish(nullptr, 0);
		expectLateReply(now);
		return true;
	}

	/* The server refused the request. Returns whether the offer may ask again; otherwise it
	 * ends without data. A refused request of an older offer only frees the slot. */
	[[nodiscard]] bool refuse(Clock::time_point now)
	{
		if (!_pending || superseded() || (_refusals >= refusalRetries))
		{
			finish(nullptr, 0);
			return waiting();
		}
		_pending.reset();
		_retryAt = now + refusalDelay * (1u << _refusals++);
		return true;
	}

	/* Time until a refused offer may ask again. */
	[[nodiscard]] Clock::duration retryRemaining(Clock::time_point now) const
	{
		return (_retryAt && (*_retryAt > now)) ? *_retryAt - now : Clock::duration::zero();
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

	/* A request was given up before its reply arrived. */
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
	unsigned _refusals = 0;
	std::optional<Clock::time_point> _retryAt;
	std::optional<std::uint64_t> _pending;
	Clock::time_point _askedAt{};
	std::optional<Clock::time_point> _lateSince;
	std::vector<std::uint8_t> _data;
};

/** When the server replaced its clipboard, by offer generation.
 *
 * A lock covers whatever the server holds when the lock arrives. If the server clipboard
 * changed while the lock was on its way, the lock covers the new files, and the format list
 * that says so follows shortly after the lock was sent. Thread safe. */
class SdlOfferHistory
{
  public:
	using Clock = SdlFileOffer::Clock;

	/* Longer than a lock needs to reach the server and the format list to come back. */
	static constexpr std::chrono::seconds lockWindow{ 2 };

	void changed(std::uint64_t generation, Clock::time_point now)
	{
		std::scoped_lock lock(_mutex);
		_changes.emplace_back(generation, now);
		if (_changes.size() > limit)
		{
			_forgotten = _changes.front().first;
			_changes.pop_front();
		}
	}

	/* Whether a lock sent at a time may have missed the files of an offer. */
	[[nodiscard]] bool lockUncertain(std::uint64_t offer, Clock::time_point lockedAt) const
	{
		std::scoped_lock lock(_mutex);
		if (_forgotten > offer)
			return true; /* the time of the first change after the offer is not known anymore */
		for (const auto& [generation, time] : _changes)
		{
			if (generation > offer)
				return time < lockedAt + lockWindow;
		}
		return false;
	}

	static constexpr std::size_t limit = 128; /* remembered changes */

  private:
	mutable std::mutex _mutex;
	std::uint64_t _forgotten = 0;
	std::deque<std::pair<std::uint64_t, Clock::time_point>> _changes;
};
