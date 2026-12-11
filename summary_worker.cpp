#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <curl/curl.h>
#include <mysql.h>
#include <nlohmann/json.hpp>

namespace
{
constexpr std::size_t KEEP_RECENT = 6;        // 保留最近 6 条（3 轮）原文不压缩
constexpr std::size_t MIN_COMPRESS_BATCH = 6; // 移出窗口的旧消息至少攒够 6 条再压

struct ConvSummaryState
{
    long long id = 0;
    std::string summaryText;
    long long upToId = 0;
    int msgCount = 0;
};

struct RawMessage
{
    long long id = 0;
    std::string role;
    std::string content;
};

std::size_t collectResponse(char *data, std::size_t size,
                            std::size_t count, void *userData)
{
    const std::size_t bytes = size * count;
    auto *out = static_cast<std::string *>(userData);
    try { out->append(data, bytes); }
    catch (...) { return 0; }
    return bytes;
}

bool loadAllConversations(MYSQL *db, std::vector<ConvSummaryState> &out)
{
    out.clear();
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "SELECT id, COALESCE(summary_text, ''), summarized_up_to_id, summarized_msg_count "
        "FROM conversations ORDER BY id ASC";

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "[summary_worker] 查询对话列表失败: " << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    long long id = 0;
    char summaryBuf[8192]{};
    unsigned long summaryLen = 0;
    long long upToId = 0;
    int msgCount = 0;

    MYSQL_BIND result[4]{};
    result[0].buffer_type = MYSQL_TYPE_LONGLONG; result[0].buffer = &id;         result[0].is_unsigned = false;
    result[1].buffer_type = MYSQL_TYPE_STRING;   result[1].buffer = summaryBuf;  result[1].buffer_length = sizeof(summaryBuf); result[1].length = &summaryLen;
    result[2].buffer_type = MYSQL_TYPE_LONGLONG; result[2].buffer = &upToId;     result[2].is_unsigned = false;
    result[3].buffer_type = MYSQL_TYPE_LONG;     result[3].buffer = &msgCount;

    if (mysql_stmt_bind_result(stmt, result) != 0 || mysql_stmt_store_result(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return false;
    }

    while (true)
    {
        const int fetched = mysql_stmt_fetch(stmt);
        if (fetched == MYSQL_NO_DATA) break;
        if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED)
        {
            mysql_stmt_close(stmt);
            return false;
        }

        ConvSummaryState st;
        st.id = id;
        st.upToId = upToId;
        st.msgCount = msgCount;
        if (fetched == MYSQL_DATA_TRUNCATED && summaryLen > sizeof(summaryBuf))
        {
            st.summaryText.resize(summaryLen);
            MYSQL_BIND full{};
            full.buffer_type = MYSQL_TYPE_STRING;
            full.buffer = st.summaryText.data();
            full.buffer_length = summaryLen;
            full.length = &summaryLen;
            if (mysql_stmt_fetch_column(stmt, &full, 1, 0) != 0)
            {
                mysql_stmt_close(stmt);
                return false;
            }
        }
        else
        {
            st.summaryText.assign(summaryBuf, summaryLen);
        }
        out.push_back(std::move(st));
    }

    mysql_stmt_close(stmt);
    return true;
}

bool loadUnsummarizedMessages(MYSQL *db, long long convId, long long afterId,
                              std::vector<RawMessage> &out)
{
    out.clear();
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "SELECT id, role, content FROM chat_messages "
        "WHERE conversation_id = ? AND id > ? ORDER BY id ASC";

    MYSQL_BIND params[2]{};
    params[0].buffer_type = MYSQL_TYPE_LONGLONG; params[0].buffer = &convId;  params[0].is_unsigned = false;
    params[1].buffer_type = MYSQL_TYPE_LONGLONG; params[1].buffer = &afterId; params[1].is_unsigned = false;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "[summary_worker] 查询未摘要消息失败: " << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    long long msgId = 0;
    char roleBuf[32]{};
    unsigned long roleLen = 0;
    char contentBuf[4096]{};
    unsigned long contentLen = 0;

    MYSQL_BIND result[3]{};
    result[0].buffer_type = MYSQL_TYPE_LONGLONG; result[0].buffer = &msgId;     result[0].is_unsigned = false;
    result[1].buffer_type = MYSQL_TYPE_STRING;   result[1].buffer = roleBuf;    result[1].buffer_length = sizeof(roleBuf);    result[1].length = &roleLen;
    result[2].buffer_type = MYSQL_TYPE_STRING;   result[2].buffer = contentBuf; result[2].buffer_length = sizeof(contentBuf); result[2].length = &contentLen;

    if (mysql_stmt_bind_result(stmt, result) != 0 || mysql_stmt_store_result(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return false;
    }

    while (true)
    {
        const int fetched = mysql_stmt_fetch(stmt);
        if (fetched == MYSQL_NO_DATA) break;
        if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED)
        {
            mysql_stmt_close(stmt);
            return false;
        }

        RawMessage m;
        m.id = msgId;
        m.role.assign(roleBuf, std::min<unsigned long>(roleLen, sizeof(roleBuf)));
        if (fetched == MYSQL_DATA_TRUNCATED && contentLen > sizeof(contentBuf))
        {
            m.content.resize(contentLen);
            MYSQL_BIND full{};
            full.buffer_type = MYSQL_TYPE_STRING;
            full.buffer = m.content.data();
            full.buffer_length = contentLen;
            full.length = &contentLen;
            if (mysql_stmt_fetch_column(stmt, &full, 2, 0) != 0)
            {
                mysql_stmt_close(stmt);
                return false;
            }
        }
        else
        {
            m.content.assign(contentBuf, contentLen);
        }
        out.push_back(std::move(m));
    }

    mysql_stmt_close(stmt);
    return true;
}

bool callSummaryLLM(const std::string &oldSummary,
                    int oldMsgCount,
                    const std::vector<RawMessage> &batch,
                    std::string &newSummary,
                    int &promptTokens,
                    int &completionTokens)
{
    const char *apiKey = std::getenv("DEEPSEEK_API_KEY");
    if (apiKey == nullptr || *apiKey == '\0')
    {
        std::cerr << "[summary_worker] 缺少 DEEPSEEK_API_KEY\n";
        return false;
    }

    std::string userPrompt;
    userPrompt += "请将“已有历史摘要”与“新增对话记录”合并压缩成一份新的结构化中文摘要（控制在 250 字以内）。\n";
    userPrompt += "严格要求：\n";
    userPrompt += "1. 分三栏输出：【用户设定与代号】、【关键事实与最新更正】、【当前讨论主线】。\n";
    userPrompt += "2. 如果新增对话中用户明确更正了旧设定（例如修改了代号、偏好、计划），必须用最新值覆盖旧值，并删除已过时的旧值，不要保留冲突。\n";
    userPrompt += "3. 只保留客观事实与设定，不要寒暄。\n\n";
    if (!oldSummary.empty())
    {
        userPrompt += "【已有历史摘要（已覆盖 " + std::to_string(oldMsgCount) + " 条消息）】\n";
        userPrompt += oldSummary + "\n\n";
    }
    userPrompt += "【新增对话记录（共 " + std::to_string(batch.size()) + " 条）】\n";
    for (const auto &m : batch)
    {
        userPrompt += m.role + ": " + m.content + "\n";
    }

    nlohmann::json req;
    req["model"] = "deepseek-flash";
    req["messages"] = nlohmann::json::array({
        {{"role", "system"}, {"content", "你是严谨的对话记忆压缩助手。"}},
        {{"role", "user"}, {"content", userPrompt}}
    });
    const std::string payload = req.dump();

    std::string reply;
    CURL *curl = curl_easy_init();
    if (!curl) return false;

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

    const CURLcode rc = ready ? curl_easy_perform(curl) : CURLE_FAILED_INIT;
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);

    if (!ready || rc != CURLE_OK || httpCode != 200)
    {
        std::cerr << "[summary_worker] 调 DeepSeek 压缩失败 rc=" << rc << " http=" << httpCode << '\n';
        return false;
    }

    try
    {
        const auto j = nlohmann::json::parse(reply);
        newSummary = j.at("choices").at(0).at("message").at("content").get<std::string>();
        promptTokens = -1;
        completionTokens = -1;
        if (j.contains("usage") && j["usage"].is_object())
        {
            promptTokens = j["usage"].value("prompt_tokens", -1);
            completionTokens = j["usage"].value("completion_tokens", -1);
        }
        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "[summary_worker] 解析摘要响应失败: " << e.what() << '\n';
        return false;
    }
}

// CAS 乐观锁原子更新：只有 summarized_up_to_id 仍等于 oldUpToId 时才写入
bool updateSummaryCAS(MYSQL *db,
                      long long convId,
                      const std::string &newSummary,
                      long long newUpToId,
                      int newMsgCount,
                      long long oldUpToId)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "UPDATE conversations "
        "SET summary_text = ?, summarized_up_to_id = ?, summarized_msg_count = ? "
        "WHERE id = ? AND summarized_up_to_id = ?";

    std::string summaryCopy = newSummary;
    unsigned long summaryLen = summaryCopy.size();

    MYSQL_BIND params[5]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;   params[0].buffer = summaryCopy.data(); params[0].buffer_length = summaryLen; params[0].length = &summaryLen;
    params[1].buffer_type = MYSQL_TYPE_LONGLONG; params[1].buffer = &newUpToId;         params[1].is_unsigned = false;
    params[2].buffer_type = MYSQL_TYPE_LONG;     params[2].buffer = &newMsgCount;
    params[3].buffer_type = MYSQL_TYPE_LONGLONG; params[3].buffer = &convId;            params[3].is_unsigned = false;
    params[4].buffer_type = MYSQL_TYPE_LONGLONG; params[4].buffer = &oldUpToId;         params[4].is_unsigned = false;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "[summary_worker] CAS 更新失败: " << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    const my_ulonglong affected = mysql_stmt_affected_rows(stmt);
    mysql_stmt_close(stmt);
    return affected > 0;
}
} // namespace

int main()
{
    const char *password = std::getenv("CPP_DB_PASSWORD");
    if (password == nullptr)
    {
        std::cerr << "[summary_worker] 请先设置 CPP_DB_PASSWORD\n";
        return 1;
    }

    MYSQL *db = mysql_init(nullptr);
    if (db == nullptr ||
        mysql_real_connect(db, "localhost", "cpp_reader", password,
                           "cpp_learning", 0, nullptr, 0) == nullptr)
    {
        std::cerr << "[summary_worker] 连接 MySQL 失败\n";
        if (db) mysql_close(db);
        return 1;
    }

    std::cout << "[summary_worker] 已启动 (KEEP_RECENT=" << KEEP_RECENT
              << ", MIN_COMPRESS_BATCH=" << MIN_COMPRESS_BATCH << ")，每 3 秒扫描一次...\n";

    while (true)
    {
        std::vector<ConvSummaryState> convs;
        if (loadAllConversations(db, convs))
        {
            for (const auto &c : convs)
            {
                std::vector<RawMessage> unsummarized;
                if (!loadUnsummarizedMessages(db, c.id, c.upToId, unsummarized))
                    continue;

                if (unsummarized.size() < KEEP_RECENT + MIN_COMPRESS_BATCH)
                    continue;

                const std::size_t compressCount = unsummarized.size() - KEEP_RECENT;
                std::vector<RawMessage> batch(unsummarized.begin(),
                                              unsummarized.begin() + compressCount);
                const long long newUpToId = batch.back().id;
                const int newMsgCount = c.msgCount + static_cast<int>(batch.size());

                std::string newSummary;
                int pTok = -1, cTok = -1;
                if (!callSummaryLLM(c.summaryText, c.msgCount, batch, newSummary, pTok, cTok))
                    continue;

                if (updateSummaryCAS(db, c.id, newSummary, newUpToId, newMsgCount, c.upToId))
                {
                    std::cout << "[summary_worker] conv=" << c.id
                              << " 摘要已更新: up_to_id " << c.upToId << "->" << newUpToId
                              << " covered=" << newMsgCount
                              << " compress_prompt_tokens=" << pTok
                              << " compress_completion_tokens=" << cTok
                              << "\n  摘要内容: " << newSummary << "\n";
                }
                else
                {
                    std::cout << "[summary_worker] conv=" << c.id
                              << " CAS 乐观锁冲突，跳过覆盖\n";
                }
            }
        }
        std::this_thread::sleep_for(std::chrono::seconds(3));
    }

    mysql_close(db);
    return 0;
}
