#include "ai_strategy.h"

#include <algorithm>
#include <cstdlib>
#include <curl/curl.h>
#include <iostream>
#include <nlohmann/json.hpp>

namespace
{
    std::size_t writeCallback(char *ptr, std::size_t size, std::size_t nmemb, void *userdata)
    {
        auto *out = static_cast<std::string *>(userdata);
        out->append(ptr, size * nmemb);
        return size * nmemb;
    }

    // 通用 OpenAI 兼容协议策略：一套代码通吃 DeepSeek / Qwen / OpenAI 等
    class OpenAICompatStrategy : public AIStrategy
    {
    public:
        OpenAICompatStrategy(std::string strategyName,
                             std::string endpointUrl,
                             std::string apiKeyEnv,
                             std::string modelName)
            : strategyName_(std::move(strategyName)),
              endpointUrl_(std::move(endpointUrl)),
              apiKeyEnv_(std::move(apiKeyEnv)),
              modelName_(std::move(modelName))
        {
        }

        std::string name() const override { return strategyName_; }

        std::string chat(std::string_view question,
                         const std::vector<std::pair<std::string, std::string>> &history,
                         std::string &outStatus,
                         const std::string &summary) override
        {
            const char *apiKey = std::getenv(apiKeyEnv_.c_str());
            if (apiKey == nullptr || apiKey[0] == '\0')
            {
                outStatus = "500 Internal Server Error";
                return "missing api key env: " + apiKeyEnv_;
            }

            nlohmann::json messages = nlohmann::json::array();
            if (!summary.empty())
            {
                messages.push_back({{"role", "system"},
                                    {"content", "以下是这段对话早期的滚动摘要（请结合摘要和近期对话准确回答）：\n" + summary}});
            }
            for (const auto &[role, content] : history)
            {
                messages.push_back({{"role", role}, {"content", content}});
            }
            messages.push_back({{"role", "user"}, {"content", std::string(question)}});

            nlohmann::json reqBody = {
                {"model", modelName_},
                {"messages", messages}};
            const std::string payload = reqBody.dump();

            CURL *curl = curl_easy_init();
            if (curl == nullptr)
            {
                outStatus = "500 Internal Server Error";
                return "curl init failed";
            }

            std::string rawResp;
            struct curl_slist *headers = nullptr;
            headers = curl_slist_append(headers, "Content-Type: application/json");
            const std::string authHeader = std::string("Authorization: Bearer ") + apiKey;
            headers = curl_slist_append(headers, authHeader.c_str());

            curl_easy_setopt(curl, CURLOPT_URL, endpointUrl_.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(payload.size()));
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &rawResp);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);

            const CURLcode res = curl_easy_perform(curl);
            long httpCode = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);

            if (res == CURLE_OPERATION_TIMEDOUT)
            {
                outStatus = "504 Gateway Timeout";
                return "upstream timeout";
            }
            if (res != CURLE_OK || httpCode != 200)
            {
                std::cerr << "[strategy] name=" << strategyName_
                          << " curl=" << res << " http=" << httpCode
                          << " body=" << rawResp << '\n';
                outStatus = "502 Bad Gateway";
                return "upstream error";
            }

            try
            {
                const auto parsed = nlohmann::json::parse(rawResp);
                const std::string reply = parsed.at("choices").at(0).at("message").at("content").get<std::string>();
                if (parsed.contains("usage"))
                {
                    const auto &u = parsed["usage"];
                    std::cout << "[strategy] name=" << strategyName_
                              << " model=" << modelName_
                              << " prompt_tokens=" << u.value("prompt_tokens", 0)
                              << " completion_tokens=" << u.value("completion_tokens", 0) << '\n';
                }
                outStatus = "200 OK";
                return reply;
            }
            catch (const std::exception &)
            {
                outStatus = "502 Bad Gateway";
                return "invalid upstream json";
            }
        }

    private:
        std::string strategyName_;
        std::string endpointUrl_;
        std::string apiKeyEnv_;
        std::string modelName_;
    };

    // 本地模拟策略：零网络耗时，用于离线验证多态切换
    class MockStrategy : public AIStrategy
    {
    public:
        std::string name() const override { return "mock"; }

        std::string chat(std::string_view question,
                         const std::vector<std::pair<std::string, std::string>> &history,
                         std::string &outStatus,
                         const std::string &summary) override
        {
            std::cout << "[strategy] name=mock history=" << history.size()
                      << " has_summary=" << (!summary.empty()) << '\n';
            outStatus = "200 OK";
            return "[mock] echo: " + std::string(question);
        }
    };
} // namespace

StrategyFactory &StrategyFactory::instance()
{
    static StrategyFactory factory;
    return factory;
}

void StrategyFactory::registerStrategy(const std::string &name, Creator creator)
{
    creators_[name] = std::move(creator);
}

std::shared_ptr<AIStrategy> StrategyFactory::create(const std::string &name) const
{
    const auto it = creators_.find(name);
    if (it == creators_.end())
    {
        return nullptr;
    }
    return it->second();
}

std::vector<std::string> StrategyFactory::listNames() const
{
    std::vector<std::string> names;
    names.reserve(creators_.size());
    for (const auto &[k, _] : creators_)
    {
        names.push_back(k);
    }
    std::sort(names.begin(), names.end());
    return names;
}

void registerDefaultStrategies()
{
    auto &f = StrategyFactory::instance();

    f.registerStrategy("deepseek", []()
                       { return std::make_shared<OpenAICompatStrategy>(
                             "deepseek",
                             "https://api.deepseek.com/chat/completions",
                             "DEEPSEEK_API_KEY",
                             "deepseek-flash"); });

    f.registerStrategy("zhipu", []()
                       { return std::make_shared<OpenAICompatStrategy>(
                             "zhipu",
                             "https://open.bigmodel.cn/api/paas/v4/chat/completions",
                             "ZHIPU_API_KEY",
                             "glm-4-flash"); });

    f.registerStrategy("qwen", []()
                       { return std::make_shared<OpenAICompatStrategy>(
                             "qwen",
                             "https://ws-uzyqxgblu229ocm4.cn-beijing.maas.aliyuncs.com/compatible-mode/v1/chat/completions",
                             "DASHSCOPE_API_KEY",
                             "qwen-plus"); });

    f.registerStrategy("siliconflow", []()
                       { return std::make_shared<OpenAICompatStrategy>(
                             "siliconflow",
                             "https://api.siliconflow.cn/v1/chat/completions",
                             "SILICONFLOW_API_KEY",
                             "Qwen/Qwen2.5-7B-Instruct"); });
                             
    f.registerStrategy("mock", []()
                       { return std::make_shared<MockStrategy>(); });
}