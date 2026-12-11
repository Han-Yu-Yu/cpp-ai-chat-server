#pragma once

#include <string>
#include <string_view>
#include <utility>
#include <vector>

std::string makeChatRequest(
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &previousMessages);

std::string submitChat(
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &previousMessages,
    std::string &status);
