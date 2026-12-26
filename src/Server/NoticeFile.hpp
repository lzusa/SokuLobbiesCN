#pragma once

#include "NoticeBoard.hpp"
#include <filesystem>
#include <fstream>

namespace NoticeBoard {
// Missing/empty means withdrawn. Keep the last good version on transient errors.
inline std::optional<Notice> readFile(const std::filesystem::path &path) {
	std::error_code error;
	const auto stamp = std::filesystem::last_write_time(path, error);
	if (error == std::errc::no_such_file_or_directory) return Notice{};
	if (error || !std::filesystem::is_regular_file(path, error)) return {};
	std::ifstream file(path, std::ios::binary);
	if (!file) return {};
	char bytes[MaxBytes + 4];
	file.read(bytes, sizeof(bytes));
	if (file.bad() || !file.eof() || std::filesystem::last_write_time(path, error) != stamp || error) return {};
	std::string text(bytes, static_cast<size_t>(file.gcount()));
	if (text.compare(0, 3, "\xef\xbb\xbf") == 0) text.erase(0, 3);
	if (text.size() > MaxBytes) return {};
	if (text.find_first_not_of(" \r\n\t") == std::string::npos) return Notice{};
	if (!ClientNames::validRatingName(text)) return {};
	return Notice{static_cast<int64_t>(stamp.time_since_epoch().count()), std::move(text)};
}
}
