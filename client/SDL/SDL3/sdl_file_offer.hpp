/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

// The format-data response PDU has no request ID. Keep the slot occupied
// across clipboard changes so an old reply is never used for a newer offer.
class SdlFileOffer
{
  public:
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
	}

	[[nodiscard]] bool pending() const { return _pending.has_value(); }
	[[nodiscard]] bool waiting() const { return _format && !_ready; }
	[[nodiscard]] const std::vector<std::uint8_t>& data() const { return _data; }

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

  private:
	std::uint64_t _generation = 0;
	std::uint32_t _format = 0;
	bool _ready = false;
	std::optional<std::uint64_t> _pending;
	std::vector<std::uint8_t> _data;
};
