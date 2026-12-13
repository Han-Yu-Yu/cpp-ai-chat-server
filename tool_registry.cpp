#include "tool_registry.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <iostream>
#include <sstream>

namespace
{
bool tryParseToolCall(const std::string &reply,
                      std::string &outToolName,
                      nlohmann::json &outArgs)
{
    const auto left = reply.find('{');
    const auto right = reply.rfind('}');
    if (left == std::string::npos || right == std::string::npos || right <= left)
    {
        return false;
    }

    try
    {
        const auto obj = nlohmann::json::parse(reply.substr(left, right - left + 1));
        if (!obj.is_object() || !obj.contains("tool") || !obj["tool"].is_string())
        {
            return false;
        }
        outToolName = obj["tool"].get<std::string>();
        if (obj.contains("args") && obj["args"].is_object())
        {
            outArgs = obj["args"];
        }
        else
        {
            outArgs = nlohmann::json::object();
        }
        return !outToolName.empty();
    }
    catch (const std::exception &)
    {
        return false;
    }
}

std::string toolGetCurrentTime(const nlohmann::json &)
{
    const std::time_t now = std::time(nullptr);
    std::tm localTm{};
    localtime_r(&now, &localTm);

    std::ostringstream oss;
    oss << std::put_time(&localTm, "%Y-%m-%d %H:%M:%S");
    return oss.str();
}

std::string toolCalculate(const nlohmann::json &args)
{
    if (!args.contains("op") || !args["op"].is_string() ||
        !args.contains("a") || !args["a"].is_number() ||
        !args.contains("b") || !args["b"].is_number())
    {
        return "错误：参数不合法，需要字符串 op(add/sub/mul/div) 以及数字 a、b";
    }

    const std::string op = args["op"].get<std::string>();
    const double a = args["a"].get<double>();
    const double b = args["b"].get<double>();
    double res = 0.0;

    if (op == "add")
    {
        res = a + b;
    }
    else if (op == "sub")
    {
        res = a - b;
    }
    else if (op == "mul")
    {
        res = a * b;
    }
    else if (op == "div")
    {
        if (std::fabs(b) < 1e-12)
        {
            return "错误：除数不能为 0";
        }
        res = a / b;
    }
    else
    {
        return "错误：不支持的运算符 " + op + "（仅支持 add/sub/mul/div）";
    }

    std::ostringstream oss;
    oss << std::setprecision(15) << res;
    return oss.str();
}
} // namespace

ToolRegistry &ToolRegistry::instance()
{
    static ToolRegistry registry;
    return registry;
}

void ToolRegistry::registerTool(ToolSpec spec)
{
    const std::string key = spec.name;
    tools_[key] = std::move(spec);
}

bool ToolRegistry::invoke(const std::string &name,
                          const nlohmann::json &args,
                          std::string &outResult) const
{
    const auto it = tools_.find(name);
    if (it == tools_.end())
    {
        outResult = "错误：未注册的工具 " + name;
        return false;
    }

    try
    {
        outResult = it->second.handler(args);
        return true;
    }
    catch (const std::exception &e)
    {
        outResult = std::string("工具执行异常：") + e.what();
        return false;
    }
}

std::string ToolRegistry::buildSystemPrompt() const
{
    std::ostringstream oss;
    oss << "你可以按需调用以下本地工具来获得准确信息：\n";
    for (const auto &[_, spec] : tools_)
    {
        oss << "- " << spec.name << "：" << spec.description << "\n";
    }
    oss << "\n调用规则：\n"
        << "1. 如果普通问答无需工具即可回答，请直接用自然语言回答。\n"
        << "2. 如果需要实时时间或精确数学计算，请【只输出一行纯 JSON】，不要输出任何其他文字，格式为：\n"
        << "{\"tool\":\"工具名\",\"args\":{...}}\n";
    return oss.str();
}

nlohmann::json ToolRegistry::listToolsJson() const
{
    std::vector<std::string> names;
    names.reserve(tools_.size());
    for (const auto &[k, _] : tools_)
    {
        names.push_back(k);
    }
    std::sort(names.begin(), names.end());

    nlohmann::json arr = nlohmann::json::array();
    for (const auto &n : names)
    {
        const auto &spec = tools_.at(n);
        arr.push_back({{"name", spec.name}, {"description", spec.description}});
    }
    return arr;
}

void registerDefaultTools()
{
    auto &reg = ToolRegistry::instance();

    reg.registerTool({
        "get_current_time",
        "获取服务器当前精确本地时间（YYYY-MM-DD HH:MM:SS），无需参数，args 传 {}",
        toolGetCurrentTime});

    reg.registerTool({
        "calculate",
        "精确四则运算，args 必须包含 op(add/sub/mul/div)、数字 a 和数字 b，例如 {\"op\":\"mul\",\"a\":987654,\"b\":123456}",
        toolCalculate});
}

std::string runChatWithTools(
    AIStrategy &strategy,
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &history,
    std::string &outStatus,
    const std::string &summary)
{
    std::string stage1Summary = ToolRegistry::instance().buildSystemPrompt();
    if (!summary.empty())
    {
        stage1Summary += "\n以下是对话早期滚动摘要：\n" + summary;
    }

    const std::string firstReply = strategy.chat(question, history, outStatus, stage1Summary);
    if (outStatus != "200 OK")
    {
        return firstReply;
    }

    std::string toolName;
    nlohmann::json toolArgs;
    if (!tryParseToolCall(firstReply, toolName, toolArgs))
    {
        return firstReply;
    }

    std::string toolResult;
    const bool ok = ToolRegistry::instance().invoke(toolName, toolArgs, toolResult);
    std::cout << "[tool] invoke=" << toolName
              << " ok=" << (ok ? 1 : 0)
              << " args=" << toolArgs.dump()
              << " result=" << toolResult << '\n';

    auto stage2History = history;
    stage2History.emplace_back("user", std::string(question));
    stage2History.emplace_back("assistant", firstReply);

    const std::string stage2Prompt =
        "本地工具 " + toolName + " 执行完成，真实返回结果如下：\n" +
        toolResult +
        "\n请直接根据这个真实结果用自然语言简洁回答用户的原始问题，不要再输出 JSON。";

    return strategy.chat(stage2Prompt, stage2History, outStatus, summary);
}
