#ifndef SOKULOBBIES_MESSAGE_ADMISSION_HPP
#define SOKULOBBIES_MESSAGE_ADMISSION_HPP

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

// Per TCP connection, not per IP: several legitimate players may share a NAT.
// The owner serializes access. Clock injection keeps refill tests deterministic.
class MessageAdmission {
public:
	using Clock = std::chrono::steady_clock;
	enum class Kind : size_t { Chat, PrivateMessage, Command, Report, BlockSync, BlockQuery, Idle, Count };
	static constexpr size_t KIND_COUNT = static_cast<size_t>(Kind::Count);
	struct Snapshot {
		std::array<uint64_t, KIND_COUNT> accepted{};
		std::array<uint64_t, KIND_COUNT> dropped{};
		uint64_t notices = 0;
	};
	struct Decision { Kind kind; bool allowed; bool notify; bool disconnect; };

	static Kind classify(std::string_view message)
	{
		if (message.empty() || message.front() != '/') return Kind::Chat;
		// Match the command parser's escaping, so /m\\sg cannot bypass /msg limits.
		std::string command;
		bool escaped = false;
		for (char c : message.substr(1)) {
			if (escaped) { command += c; escaped = false; }
			else if (c == '\\') escaped = true;
			else if (std::isspace(static_cast<unsigned char>(c))) break;
			else command += c;
		}
		if (command == "__idle" || command == "__idlecap") return Kind::Idle;
		if (command == "msg") return Kind::PrivateMessage;
		if (command == "report") return Kind::Report;
		if (command == "__blockreset" || command == "__blockname" ||
			command == "__blockipentry" || command == "__blockready") return Kind::BlockSync;
		if (command == "__blockcap" || command == "__blockopponentip" || command == "__speccap") return Kind::BlockQuery;
		return Kind::Command;
	}

	static const char *name(Kind kind)
	{
		switch (kind) {
		case Kind::Chat: return "chat";
		case Kind::PrivateMessage: return "private";
		case Kind::Command: return "command";
		case Kind::Idle: return "idle";
		case Kind::Report: return "report";
		case Kind::BlockSync: return "block-sync";
		case Kind::BlockQuery: return "block-query";
		default: return "unknown";
		}
	}

	Decision admit(std::string_view message, size_t wireBytes, Clock::time_point now = Clock::now())
	{
		const auto kind = classify(message);
		const auto index = static_cast<size_t>(kind);
		bool allowed;
		bool disconnect;
		if (kind == Kind::BlockSync) {
			// Do not silently drop entries and then accept READY with an incomplete
			// blacklist. Excessive sync closes only the abusive source connection.
			allowed = _sync.canTake(1, now) && _syncBytes.canTake(wireBytes, now);
			disconnect = !allowed;
			if (allowed) { _sync.take(1); _syncBytes.take(wireBytes); }
		} else {
			const bool transportBudget = _messages.canTake(1, now) && _bytes.canTake(wireBytes, now);
			disconnect = !transportBudget;
			if (transportBudget) { _messages.take(1); _bytes.take(wireBytes); }
			auto &bucket = kind == Kind::Chat || kind == Kind::PrivateMessage ? _chat :
				kind == Kind::Idle ? _idle : kind == Kind::Report ? _reports : kind == Kind::BlockQuery ? _queries : _commands;
			allowed = transportBudget && bucket.canTake(1, now);
			if (allowed) bucket.take(1);
		}
		if (allowed) { ++_stats.accepted[index]; return {kind, true, false, false}; }
		++_stats.dropped[index];
		const bool notify = !disconnect && allowNotice(now);
		return {kind, false, notify, disconnect};
	}
	bool allowNotice(Clock::time_point now = Clock::now()) {
		if (_noticeSent && now - _lastNotice < std::chrono::seconds(5)) return false;
		_noticeSent = true; _lastNotice = now; ++_stats.notices;
		return true;
	}

	Snapshot snapshot() const { return _stats; }

private:
	struct Bucket {
		double rate, capacity, tokens;
		Clock::time_point updated{};
		bool initialized = false;
		Bucket(double rate, double capacity) : rate(rate), capacity(capacity), tokens(capacity) {}
		bool canTake(double cost, Clock::time_point now) {
			if (!initialized) { updated = now; initialized = true; }
			if (now > updated) {
				tokens = (std::min)(capacity, tokens + std::chrono::duration<double>(now - updated).count() * rate);
				updated = now;
			}
			return tokens >= cost;
		}
		void take(double cost) { tokens -= cost; }
	};
	Bucket _chat{2, 6}; // Shared by public chat and /msg, including escaped spellings.
	Bucket _idle{2, 6}; // Capability plus coalesced reports, still subject to transport limits.
	Bucket _commands{2, 6};
	Bucket _reports{0.1, 2};
	Bucket _queries{2, 6};
	Bucket _messages{64, 128}; // Hard abuse ceiling, counts rejected attempts too.
	Bucket _bytes{128 * 1024, 256 * 1024};
	Bucket _sync{128, 4096}; // Large initial list sync does not consume chat tokens.
	Bucket _syncBytes{128 * 1024, 8 * 1024 * 1024};
	Snapshot _stats;
	bool _noticeSent = false;
	Clock::time_point _lastNotice{};
};

#endif
