#pragma once
#include <string>
#include <string_view>

std::string normalizeDiscSerial(std::string_view elfName);

const char* getGameName(const std::string& gameId);