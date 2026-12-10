/* SPDX-License-Identifier: Apache-2.0 */
#include "../sdl_file_offer.hpp"

#include <cstdlib>

static void check(bool result)
{
	if (!result)
		std::abort();
}

int main()
{
	const std::uint8_t first[] = { 1, 2, 3 };
	const std::uint8_t second[] = { 4, 5 };
	SdlFileOffer offer;

	check(offer.start() == 0);
	offer.replace(101);
	check(offer.waiting());
	check(offer.start() == 101);
	check(offer.pending());
	check(offer.start() == 0);

	// A new remote offer does not free the wire slot. The old reply is ignored.
	offer.replace(102);
	check(offer.start() == 0);
	offer.finish(first, sizeof(first));
	check(offer.data().empty());
	check(offer.waiting());
	check(offer.start() == 102);
	offer.finish(second, sizeof(second));
	check(!offer.waiting());
	check(!offer.pending());
	check(offer.data() == std::vector<std::uint8_t>({ 4, 5 }));

	// A failed offer must not cause another request for another MIME alias.
	offer.replace(103);
	check(offer.start() == 103);
	offer.finish(nullptr, 0);
	check(offer.start() == 0);
	check(offer.data().empty());

	// Replacing with text (or a local copy) invalidates an in-flight reply.
	offer.replace(104);
	check(offer.start() == 104);
	offer.replace();
	offer.finish(first, sizeof(first));
	check(offer.data().empty());
	check(!offer.waiting());
	check(!offer.pending());

	offer.replace(105);
	check(offer.start() == 105);
	offer.disconnect();
	offer.finish(first, sizeof(first));
	check(!offer.pending());
	check(offer.data().empty());

	offer.replace(106);
	check(offer.start() == 106);
	offer.finish(first, 16 * 1024 * 1024 + 1);
	check(!offer.waiting());
	check(offer.data().empty());
	return EXIT_SUCCESS;
}
