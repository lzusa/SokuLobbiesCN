#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>
#include "Utf8Name.hpp"

namespace NoticeBoard {
constexpr int32_t Channel = INT32_MIN + 735;
constexpr size_t MaxBytes = 4096;
constexpr size_t Chunk = 1152;

inline uint64_t cacheKey(const std::string &value) {
	uint64_t result = 14695981039346656037ULL;
	for (unsigned char byte : value) result = (result ^ byte) * 1099511628211ULL;
	return result;
}

// The server's file clock is opaque to clients. Never compare it to local wall time.
struct Notice {
	int64_t modified = 0;
	std::string text;

	std::string revision() const {
		return std::to_string(modified) + "-" + std::to_string(cacheKey(text));
	}

	bool operator==(const Notice &other) const {
		return modified == other.modified && text == other.text;
	}

	std::vector<std::string> frames() const {
		std::vector<std::string> result;
		size_t offset = 0;
		do {
			size_t end = (std::min)(offset + Chunk, text.size());
			while (end < text.size() && end > offset && (text[end] & 0xc0) == 0x80) --end;
			if (end == offset && !text.empty()) return {};
			result.push_back(std::to_string(modified) + " " + std::to_string(offset) + " " +
				std::to_string(text.size()) + "\n" + text.substr(offset, end - offset));
			offset = end;
		} while (offset < text.size());
		return result;
	}
};

// Ordered TCP frames. A partial update must never replace a complete notice.
class Receiver {
	Notice pending;
	size_t expected = 0;
public:
	std::optional<Notice> accept(const std::string &frame) {
		const auto split = frame.find('\n');
		if (split == std::string::npos || split > 48) return {};
		std::istringstream header(frame.substr(0, split));
		int64_t modified;
		size_t offset, total;
		const auto part = frame.substr(split + 1);
		if (!(header >> modified >> offset >> total) || !header.eof() || total > MaxBytes ||
			offset > total || part.size() > Chunk || part.size() > total - offset ||
			(part.empty() ? total != 0 : !ClientNames::validRatingName(part))) return {};
		if (!offset) {
			pending = {modified, {}};
			expected = total;
		}
		if (offset != pending.text.size() || pending.modified != modified || expected != total) return {};
		pending.text += part;
		if (pending.text.size() != total) return {};
		expected = 0;
		return std::move(pending);
	}
};
}
