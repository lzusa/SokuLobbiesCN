#pragma once
#include "nlohmann/json.hpp"
#include <optional>
#include <stdexcept>
#include <string>

#if defined(_MSC_VER) && !defined(_CPPUNWIND)
#error Ratings JSON handling requires C++ exception unwinding (/EHsc)
#endif

inline nlohmann::json parseRatingsJson(const std::string &text)
{
	// Never let the JSON library's parse-error policy terminate the game.
	auto root = nlohmann::json::parse(text, nullptr, false);
	if (root.is_discarded() || !root.is_object())
		throw std::runtime_error("Invalid ratings JSON response");
	return root;
}

inline std::optional<double> cumulativeWinPercent(const nlohmann::json &player)
{
	const auto wins = player.find("wins");
	const auto losses = player.find("losses");
	if (wins == player.end() || losses == player.end() ||
		!wins->is_number_integer() || !losses->is_number_integer())
		return std::nullopt;
	const double won = wins->get<double>();
	const double lost = losses->get<double>();
	if (won < 0 || lost < 0 || won + lost == 0)
		return std::nullopt;
	return 100.0 * won / (won + lost);
}
