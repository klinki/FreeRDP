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
	using Clock = SdlFileOffer::Clock;
	const auto t0 = Clock::time_point{} + std::chrono::hours(1);
	SdlFileOffer offer;

	check(offer.start(t0) == 0);
	offer.replace(101);
	check(offer.waiting());
	check(offer.start(t0) == 101);
	check(offer.pending());
	check(offer.start(t0) == 0);

	// A new remote offer does not free the wire slot. The old reply is ignored.
	offer.replace(102);
	check(offer.start(t0) == 0);
	offer.finish(first, sizeof(first));
	check(offer.data().empty());
	check(offer.waiting());
	check(offer.start(t0) == 102);
	offer.finish(second, sizeof(second));
	check(!offer.waiting());
	check(!offer.pending());
	check(offer.data() == std::vector<std::uint8_t>({ 4, 5 }));

	// A failed offer must not cause another request for another MIME alias.
	offer.replace(103);
	check(offer.start(t0) == 103);
	offer.finish(nullptr, 0);
	check(offer.start(t0) == 0);
	check(offer.data().empty());

	// Replacing with text (or a local copy) invalidates an in-flight reply.
	offer.replace(104);
	check(offer.start(t0) == 104);
	offer.replace();
	offer.finish(first, sizeof(first));
	check(offer.data().empty());
	check(!offer.waiting());
	check(!offer.pending());

	offer.replace(105);
	check(offer.start(t0) == 105);
	offer.disconnect();
	offer.finish(first, sizeof(first));
	check(!offer.pending());
	check(offer.data().empty());

	offer.replace(106);
	check(offer.start(t0) == 106);
	offer.finish(first, 16 * 1024 * 1024 + 1);
	check(!offer.waiting());
	check(offer.data().empty());

	// A timed-out reply occupies the slot, but only for a limited time.
	offer.expectLateReply(t0);
	check(offer.lateReplyOutstanding(t0 + std::chrono::seconds(1)));
	check(offer.lateReplyRemaining(t0 + std::chrono::seconds(10)) ==
	      SdlFileOffer::lateReplyLimit - std::chrono::seconds(10));
	check(!offer.lateReplyOutstanding(t0 + SdlFileOffer::lateReplyLimit));
	check(offer.lateReplyRemaining(t0 + SdlFileOffer::lateReplyLimit) == Clock::duration::zero());

	// A reply that arrives in time frees the slot at once.
	offer.expectLateReply(t0);
	offer.lateReplyArrived();
	check(!offer.lateReplyOutstanding(t0));

	// Disconnect forgets an outstanding reply, and each offer has a new generation.
	offer.expectLateReply(t0);
	const auto generation = offer.generation();
	offer.disconnect();
	check(!offer.lateReplyOutstanding(t0));
	check(offer.generation() != generation);

	// A refused request is repeated after a growing delay, then given up.
	offer.replace(107);
	auto now = t0;
	for (unsigned retry = 0; retry < SdlFileOffer::refusalRetries; retry++)
	{
		check(offer.start(t0) == 107);
		check(offer.refuse(now));
		check(offer.waiting() && !offer.pending());
		const auto delay = SdlFileOffer::refusalDelay * (1u << retry);
		check(offer.retryRemaining(now) == delay);
		now += delay;
		check(offer.retryRemaining(now) == Clock::duration::zero());
	}
	check(offer.start(t0) == 107);
	check(!offer.refuse(now));
	check(!offer.waiting() && offer.data().empty());

	// A repeated request can succeed.
	offer.replace(108);
	check(offer.start(t0) == 108);
	check(offer.refuse(now));
	check(offer.start(t0) == 108);
	offer.finish(second, sizeof(second));
	check(!offer.waiting() && (offer.data().size() == sizeof(second)));

	// A newer offer does not inherit the delay, nor the refusal of the older request.
	offer.replace(109);
	check(offer.start(t0) == 109);
	check(offer.refuse(now));
	offer.replace(110);
	check(offer.retryRemaining(now) == Clock::duration::zero());
	check(offer.start(t0) == 110);
	offer.replace(111);
	check(offer.superseded());
	check(offer.refuse(now));
	check(offer.retryRemaining(now) == Clock::duration::zero());
	check(offer.start(t0) == 111);
	offer.replace();
	check(!offer.refuse(now));

	// A request without any reply is given up after a while, and so is its offer.
	offer.replace(112);
	check(offer.start(t0) == 112);
	check(offer.replyRemaining(t0 + std::chrono::seconds(20)) ==
	      SdlFileOffer::replyLimit - std::chrono::seconds(20));
	check(!offer.expire(t0 + SdlFileOffer::replyLimit - std::chrono::seconds(1)));
	check(offer.pending());
	check(offer.replyRemaining(t0 + SdlFileOffer::replyLimit) == Clock::duration::zero());
	check(offer.expire(t0 + SdlFileOffer::replyLimit));
	check(!offer.pending() && !offer.waiting() && offer.data().empty());
	check(!offer.expire(t0 + SdlFileOffer::replyLimit));
	// Its reply may still come, and must not answer the next request.
	check(offer.lateReplyOutstanding(t0 + SdlFileOffer::replyLimit));
	check(!offer.lateReplyOutstanding(t0 + SdlFileOffer::replyLimit + SdlFileOffer::lateReplyLimit));

	// When a newer offer is waiting, only the slot is freed.
	offer.replace(113);
	check(offer.start(t0) == 113);
	offer.replace(114);
	check(offer.expire(t0 + SdlFileOffer::replyLimit));
	check(offer.waiting());
	check(offer.start(t0) == 114);

	// A lock may have missed an offer that was replaced right after the lock was sent.
	SdlOfferHistory history;
	check(!history.lockUncertain(5, t0));
	history.changed(5, t0);
	check(!history.lockUncertain(5, t0));
	history.changed(7, t0 + std::chrono::seconds(10));
	check(history.lockUncertain(5, t0 + std::chrono::milliseconds(9500)));
	check(!history.lockUncertain(5, t0 + std::chrono::seconds(1)));
	check(!history.lockUncertain(7, t0 + std::chrono::milliseconds(9500)));
	// Only the first change after the offer counts.
	history.changed(9, t0 + std::chrono::seconds(20));
	check(!history.lockUncertain(5, t0 + std::chrono::seconds(1)));
	// A lock stays uncertain when the change that made it so is no longer remembered.
	check(history.lockUncertain(7, t0 + std::chrono::milliseconds(19500)));
	for (std::uint64_t x = 0; x < SdlOfferHistory::limit + 2; x++)
		history.changed(10 + x, t0 + std::chrono::minutes(1));
	check(history.lockUncertain(7, t0 + std::chrono::milliseconds(19500)));
	return EXIT_SUCCESS;
}
