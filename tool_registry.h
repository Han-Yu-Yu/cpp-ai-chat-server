#pragma once

#include "ai_strategy.h"

#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

struct ToolSpec
{
    std::string name;
    std::string description;
    std::function<std::string(const nlohmann::json &args)> handler;
};

class ToolRegistry
{
public:
    static ToolRegistry &instance();

    void registerTool(ToolSpec spec);
    bool invoke(const std::string &name,
                const nlohmann::json &args,
                std::string &outResult) const;
    std::string buildSystemPrompt() const;
    nlohmann::json listToolsJson() const;

private:
    ToolRegistry() = default;
    std::unordered_map<std::string, ToolSpec> tools_;
};

void registerDefaultTools();

std::string runChatWithTools(
    AIStrategy &strategy,
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &history,
    std::string &outStatus,
    const std::string &summary = "");
