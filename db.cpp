#include "db.h"

#include <algorithm>
#include <iostream>

int findUser(MYSQL *db, unsigned long long userId, std::string &name)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return -1;

    const std::string sql = "SELECT name FROM lesson_users WHERE id = ?";
    MYSQL_BIND input{};
    input.buffer_type = MYSQL_TYPE_LONGLONG;
    input.buffer = &userId;
    input.is_unsigned = true;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &input) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return -1;
    }

    char nameBytes[401]{};
    unsigned long nameLength = 0;
    MYSQL_BIND output{};
    output.buffer_type = MYSQL_TYPE_STRING;
    output.buffer = nameBytes;
    output.buffer_length = sizeof(nameBytes);
    output.length = &nameLength;

    if (mysql_stmt_bind_result(stmt, &output) != 0)
    {
        mysql_stmt_close(stmt);
        return -1;
    }

    const int fetchStatus = mysql_stmt_fetch(stmt);
    if (fetchStatus == 0)
    {
        name.assign(nameBytes, nameLength);
        mysql_stmt_close(stmt);
        return 1;
    }
    mysql_stmt_close(stmt);
    return fetchStatus == MYSQL_NO_DATA ? 0 : -1;
}

int findPasswordHash(MYSQL *db, std::string_view username, std::string &hash)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return -1;

    std::string usernameText(username);
    unsigned long usernameLength = usernameText.size();

    MYSQL_BIND input{};
    input.buffer_type = MYSQL_TYPE_STRING;
    input.buffer = usernameText.data();
    input.buffer_length = usernameLength;
    input.length = &usernameLength;

    const std::string sql =
        "SELECT password_hash FROM lesson_accounts WHERE username = ?";

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &input) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return -1;
    }

    char hashBytes[256]{};
    unsigned long hashLength = 0;
    MYSQL_BIND output{};
    output.buffer_type = MYSQL_TYPE_STRING;
    output.buffer = hashBytes;
    output.buffer_length = sizeof(hashBytes);
    output.length = &hashLength;

    if (mysql_stmt_bind_result(stmt, &output) != 0)
    {
        mysql_stmt_close(stmt);
        return -1;
    }

    const int fetched = mysql_stmt_fetch(stmt);
    if (fetched == 0)
    {
        hash.assign(hashBytes, hashLength);
        mysql_stmt_close(stmt);
        return 1;
    }
    mysql_stmt_close(stmt);
    return fetched == MYSQL_NO_DATA ? 0 : -1;
}

bool loadChatHistory(MYSQL *db,
                     long long conversationId,
                     std::vector<std::pair<std::string, std::string>> &messages,
                     int limit,
                     long long afterId)
{
    messages.clear();
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "SELECT role, content FROM chat_messages "
        "WHERE conversation_id = ? AND id > ? ORDER BY id DESC LIMIT ?";

    MYSQL_BIND params[3]{};
    params[0].buffer_type = MYSQL_TYPE_LONGLONG;
    params[0].buffer = &conversationId;
    params[0].is_unsigned = false;

    params[1].buffer_type = MYSQL_TYPE_LONGLONG;
    params[1].buffer = &afterId;
    params[1].is_unsigned = false;

    params[2].buffer_type = MYSQL_TYPE_LONG;
    params[2].buffer = &limit;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "查询聊天记录失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    char roleBuf[32]{};
    unsigned long roleLen = 0;
    char contentBuf[4096]{};
    unsigned long contentLen = 0;

    MYSQL_BIND result[2]{};
    result[0].buffer_type = MYSQL_TYPE_STRING;
    result[0].buffer = roleBuf;
    result[0].buffer_length = sizeof(roleBuf);
    result[0].length = &roleLen;

    result[1].buffer_type = MYSQL_TYPE_STRING;
    result[1].buffer = contentBuf;
    result[1].buffer_length = sizeof(contentBuf);
    result[1].length = &contentLen;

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

        std::string role(roleBuf, std::min<unsigned long>(roleLen, sizeof(roleBuf)));
        std::string content;

        if (fetched == MYSQL_DATA_TRUNCATED && contentLen > sizeof(contentBuf))
        {
            content.resize(contentLen);
            MYSQL_BIND fullContent{};
            fullContent.buffer_type = MYSQL_TYPE_STRING;
            fullContent.buffer = content.data();
            fullContent.buffer_length = contentLen;
            fullContent.length = &contentLen;
            if (mysql_stmt_fetch_column(stmt, &fullContent, 1, 0) != 0)
            {
                mysql_stmt_close(stmt);
                return false;
            }
        }
        else
        {
            content.assign(contentBuf, contentLen);
        }
        messages.emplace_back(std::move(role), std::move(content));
    }

    mysql_stmt_close(stmt);
    std::reverse(messages.begin(), messages.end());
    return true;
}

bool loadConversationSummary(MYSQL *db,
                             long long conversationId,
                             std::string &summaryText,
                             long long &summarizedUpToId,
                             int &summarizedMsgCount)
{
    summaryText.clear();
    summarizedUpToId = 0;
    summarizedMsgCount = 0;

    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "SELECT COALESCE(summary_text, ''), summarized_up_to_id, summarized_msg_count "
        "FROM conversations WHERE id = ?";

    MYSQL_BIND param{};
    param.buffer_type = MYSQL_TYPE_LONGLONG;
    param.buffer = &conversationId;
    param.is_unsigned = false;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &param) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "读取对话摘要失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    char summaryBuf[8192]{};
    unsigned long summaryLen = 0;
    long long upToId = 0;
    int msgCount = 0;

    MYSQL_BIND result[3]{};
    result[0].buffer_type = MYSQL_TYPE_STRING;
    result[0].buffer = summaryBuf;
    result[0].buffer_length = sizeof(summaryBuf);
    result[0].length = &summaryLen;

    result[1].buffer_type = MYSQL_TYPE_LONGLONG;
    result[1].buffer = &upToId;
    result[1].is_unsigned = false;

    result[2].buffer_type = MYSQL_TYPE_LONG;
    result[2].buffer = &msgCount;

    if (mysql_stmt_bind_result(stmt, result) != 0 || mysql_stmt_store_result(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return false;
    }

    const int fetched = mysql_stmt_fetch(stmt);
    if (fetched == MYSQL_NO_DATA)
    {
        mysql_stmt_close(stmt);
        return true;
    }
    if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED)
    {
        mysql_stmt_close(stmt);
        return false;
    }

    if (fetched == MYSQL_DATA_TRUNCATED && summaryLen > sizeof(summaryBuf))
    {
        summaryText.resize(summaryLen);
        MYSQL_BIND fullSummary{};
        fullSummary.buffer_type = MYSQL_TYPE_STRING;
        fullSummary.buffer = summaryText.data();
        fullSummary.buffer_length = summaryLen;
        fullSummary.length = &summaryLen;
        if (mysql_stmt_fetch_column(stmt, &fullSummary, 0, 0) != 0)
        {
            mysql_stmt_close(stmt);
            return false;
        }
    }
    else
    {
        summaryText.assign(summaryBuf, summaryLen);
    }

    summarizedUpToId = upToId;
    summarizedMsgCount = msgCount;
    mysql_stmt_close(stmt);
    return true;
}

bool createConversation(MYSQL *db,
                        std::string_view username,
                        std::string_view title,
                        long long &newId)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "INSERT INTO conversations (username, title) VALUES (?, ?)";

    std::string userText(username);
    std::string titleText(title.empty() ? "新对话" : title);
    unsigned long userLen = userText.size();
    unsigned long titleLen = titleText.size();

    MYSQL_BIND params[2]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;
    params[0].buffer = userText.data();
    params[0].buffer_length = userLen;
    params[0].length = &userLen;

    params[1].buffer_type = MYSQL_TYPE_STRING;
    params[1].buffer = titleText.data();
    params[1].buffer_length = titleLen;
    params[1].length = &titleLen;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "创建对话失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    newId = static_cast<long long>(mysql_stmt_insert_id(stmt));
    mysql_stmt_close(stmt);
    return true;
}

bool listConversations(MYSQL *db,
                       std::string_view username,
                       std::vector<std::pair<long long, std::string>> &out)
{
    out.clear();
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return false;

    const std::string sql =
        "SELECT id, title FROM conversations WHERE username = ? ORDER BY id DESC";

    std::string userText(username);
    unsigned long userLen = userText.size();
    MYSQL_BIND param{};
    param.buffer_type = MYSQL_TYPE_STRING;
    param.buffer = userText.data();
    param.buffer_length = userLen;
    param.length = &userLen;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &param) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "查询对话列表失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    long long id = 0;
    char titleBuf[256]{};
    unsigned long titleLen = 0;

    MYSQL_BIND result[2]{};
    result[0].buffer_type = MYSQL_TYPE_LONGLONG;
    result[0].buffer = &id;
    result[0].is_unsigned = false;

    result[1].buffer_type = MYSQL_TYPE_STRING;
    result[1].buffer = titleBuf;
    result[1].buffer_length = sizeof(titleBuf);
    result[1].length = &titleLen;

    if (mysql_stmt_bind_result(stmt, result) != 0 || mysql_stmt_store_result(stmt) != 0)
    {
        mysql_stmt_close(stmt);
        return false;
    }

    while (mysql_stmt_fetch(stmt) == 0)
    {
        out.emplace_back(id, std::string(titleBuf, std::min<unsigned long>(titleLen, sizeof(titleBuf))));
    }

    mysql_stmt_close(stmt);
    return true;
}

int checkConversationOwner(MYSQL *db, long long conversationId, std::string_view username)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return -1;

    const std::string sql = "SELECT username FROM conversations WHERE id = ?";
    MYSQL_BIND param{};
    param.buffer_type = MYSQL_TYPE_LONGLONG;
    param.buffer = &conversationId;
    param.is_unsigned = false;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &param) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "检查对话归属失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return -1;
    }

    char ownerBuf[128]{};
    unsigned long ownerLen = 0;
    MYSQL_BIND result{};
    result.buffer_type = MYSQL_TYPE_STRING;
    result.buffer = ownerBuf;
    result.buffer_length = sizeof(ownerBuf);
    result.length = &ownerLen;

    if (mysql_stmt_bind_result(stmt, &result) != 0)
    {
        mysql_stmt_close(stmt);
        return -1;
    }

    const int fetched = mysql_stmt_fetch(stmt);
    mysql_stmt_close(stmt);
    if (fetched == MYSQL_NO_DATA) return 0;
    if (fetched != 0) return -1;

    const std::string owner(ownerBuf, std::min<unsigned long>(ownerLen, sizeof(ownerBuf)));
    return (owner == username) ? 1 : -2;
}
