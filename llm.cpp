#include "llm.h"

#include <cstdlib>
#include <curl/curl.h>
#include <nlohmann/json.hpp>

namespace
{
std::size_t collectResponse(char *data, std::size_t size,
                            std::size_t count, void *userData)
{
    const std::size_t bytes = size * count;
    auto *response = static_cast<std::string *>(userData);
    try
    {
        response->append(data, bytes);
    }
    catch (...)
    {
        return 0;
    }
    return bytes;
}
} // namespace

std::string makeChatRequest(
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &previousMessages)
{
    nlohmann::json messages = nlohmann::json::array();
    for (const auto &[role, content] : previousMessages)
    {
        messages.push_back({{"role", role}, {"content", content}});
    }
    messages.push_back({{"role", "user"}, {"content", std::string(question)}});

    nlohmann::json request;
    request["model"] = "deepseek-flash";
    request["messages"] = messages;
    return request.dump();
}

std::string submitChat(
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &previousMessages,
    std::string &status)
{
    status = "500 Internal Server Error";
    const char *apiKey = std::getenv("DEEPSEEK_API_KEY");
    if (apiKey == nullptr || *apiKey == '\0')
        return "server missing DeepSeek key";

    std::string payload;
    try
    {
        payload = makeChatRequest(question, previousMessages);
    }
    catch (const nlohmann::json::exception &)
    {
        status = "400 Bad Request";
        return "question must be UTF-8 text";
    }
    std::string reply;

    CURL *curl = curl_easy_init();
    if (!curl)
        return "could not initialize curl";

    curl_slist *headers = curl_slist_append(nullptr, "Content-Type: application/json");
    bool ready = headers &&
                 curl_easy_setopt(curl, CURLOPT_URL, "https://api.deepseek.com/chat/completions") == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BEARER) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_XOAUTH2_BEARER, apiKey) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str()) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collectResponse) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_WRITEDATA, static_cast<void *>(&reply)) == CURLE_OK &&
                 curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L) == CURLE_OK;

    CURLcode result = ready ? curl_easy_perform(curl) : CURLE_FAILED_INIT;
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);

    if (!ready)
        return "could not configure curl";
    if (result == CURLE_OPERATION_TIMEDOUT)
    {
        status = "504 Gateway Timeout";
        return "DeepSeek timed out";
    }
    status = "502 Bad Gateway";
    if (result != CURLE_OK)
        return "could not reach DeepSeek";
    if (httpCode != 200)
        return "DeepSeek returned HTTP " + std::to_string(httpCode);

    try
    {
        auto json = nlohmann::json::parse(reply);
        std::string answer = json.at("choices").at(0).at("message").at("content").get<std::string>();
        status = "200 OK";
        return answer;
    }
    catch (const nlohmann::json::exception &)
    {
        return "unexpected DeepSeek response";
    }
}
