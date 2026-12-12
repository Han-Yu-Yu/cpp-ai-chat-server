#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

// 1. 抽象策略基类：规定所有大模型策略的统一接口
class AIStrategy
{
public:
    virtual ~AIStrategy() = default;
    virtual std::string name() const = 0;
    virtual std::string chat(
        std::string_view question,
        const std::vector<std::pair<std::string, std::string>> &history,
        std::string &outStatus,
        const std::string &summary = "") = 0;
};

// 2. 注册式工厂（单例）：彻底消除 if-else，新增模型只注册不改主流程
class StrategyFactory
{
public:
    using Creator = std::function<std::shared_ptr<AIStrategy>()>;

    static StrategyFactory &instance();

    void registerStrategy(const std::string &name, Creator creator);
    std::shared_ptr<AIStrategy> create(const std::string &name) const;
    std::vector<std::string> listNames() const;

private:
    StrategyFactory() = default;
    std::unordered_map<std::string, Creator> creators_;
};

// 启动时一次性注册所有内置策略
void registerDefaultStrategies();