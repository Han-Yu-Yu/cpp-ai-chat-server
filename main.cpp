#include <iostream>
#include <string>
#include <string_view>
#include <charconv>
#include <cstdlib>
#include <mysql.h>
#include <sodium.h>
#include <unordered_map>
#include <vector>
#include <utility>
#include <algorithm>

#include <muduo/net/Buffer.h>
#include <muduo/net/EventLoop.h>
#include <muduo/net/InetAddress.h>
#include <muduo/net/TcpConnection.h>
#include <muduo/net/TcpServer.h>

#include <nlohmann/json.hpp>

#include <curl/curl.h>
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>

// 自定义函数：连接建立或断开时，由 Muduo 调用
// 连接事件只记录日志，HTTP 请求在 onMessage 中处理。
void onConnection(const muduo::net::TcpConnectionPtr &conn)
{
    std::cout << conn->name();

    if (conn->connected())
    {
        std::cout << "client connected" << std::endl;
    }
    else
    {
        std::cout << "client disconnected" << std::endl;
    }
}

// GET /chat 的固定响应。
std::string showChat()
{
    return "chat ready";
}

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

// POST /chat 把请求正文复制进响应字符串。
std::string submitChat(
    std::string_view question,
    const std::vector<std::pair<std::string, std::string>> &previousMessages,
    std::string &status)
{
    status = "500 Internal Server Error";
    const char *apiKey = std::getenv("DEEPSEEK_API_KEY");
    if (apiKey == nullptr || *apiKey == '\0')
        return "server missing DeepSeek key";

    // payload 是要发出去的请求正文，reply 用于接收模型平台的响应正文。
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
    // 每个 setopt 都在配置同一次请求。所有设置都成功，才发送。
    bool ready = headers && curl_easy_setopt(curl, CURLOPT_URL, "https://api.deepseek.com/chat/completions") == CURLE_OK && curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BEARER) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_XOAUTH2_BEARER, apiKey) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str()) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collectResponse) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_WRITEDATA, static_cast<void *>(&reply)) == CURLE_OK && curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L) == CURLE_OK;

    // perform 执行请求。收到的每一段数据都会交给 collectResponse，追加进 reply。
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

    // 这个 reply 就是上次用终端 curl 时屏幕上看到的整份 JSON。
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

// 早期路径参数演示。当前用户路由改用 findUser 查询数据库。
std::string showUser(std::string_view userId)
{
    return "user id: " + std::string(userId);
}

// 返回 1 表示查到，0 表示没有匹配行，-1 表示数据库操作失败。
// db 由 main 登录后传入。userId 来自 URL，name 引用调用方的字符串。
int findUser(MYSQL *db, unsigned long long userId, std::string &name)
{
    // stmt 管理本次预处理语句，db 连接继续留给后续请求使用。
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr)
    {
        std::cerr << mysql_error(db) << '\n';
        return -1;
    }

    // SQL 结构固定，问号的值由下面的绑定提供。
    const std::string sql = "SELECT name FROM lesson_users WHERE id = ?";

    // 输入绑定说明整数存在哪个地址，以及如何解释这个整数。
    MYSQL_BIND input{};
    input.buffer_type = MYSQL_TYPE_LONGLONG;
    input.buffer = &userId;
    input.is_unsigned = true;

    // 按准备 SQL、绑定 ID、执行查询的顺序调用，任何一步失败就停止。
    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, &input) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return -1;
    }

    // 输出绑定指定 MySQL 将名字和实际字节数分别写到哪里。
    char nameBytes[401]{};
    unsigned long nameLength = 0;

    MYSQL_BIND output{};
    output.buffer_type = MYSQL_TYPE_STRING;
    output.buffer = nameBytes;
    output.buffer_length = sizeof(nameBytes);
    output.length = &nameLength;

    if (mysql_stmt_bind_result(stmt, &output) != 0)
    {
        std::cerr << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return -1;
    }

    // fetch 才取出一行。查到 Alice 时，数组收到 Alice，长度收到 5。
    const int fetchStatus = mysql_stmt_fetch(stmt);
    if (fetchStatus == 0)
    {
        // 把局部数组里的字节复制给调用者，语句关闭后 name 仍可用。
        name.assign(nameBytes, nameLength);
        mysql_stmt_close(stmt);
        return 1;
    }

    if (fetchStatus == MYSQL_NO_DATA)
    {
        mysql_stmt_close(stmt);
        return 0;
    }

    std::cerr << "读取查询结果失败或结果被截断：" << mysql_stmt_error(stmt) << '\n';
    mysql_stmt_close(stmt);
    return -1;
}

// 查到返回 1，查不到返回 0，数据库操作失败返回 -1。
int findPasswordHash(MYSQL *db, std::string_view username, std::string &hash)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr)
    {
        std::cerr << mysql_error(db) << '\n';
        return -1;
    }

    // 用可写的字符串保存用户名，供 C 接口的 buffer 指向。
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
        std::cerr << mysql_stmt_error(stmt) << '\n';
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
        std::cerr << mysql_stmt_error(stmt) << '\n';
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

    if (fetched != MYSQL_NO_DATA)
    {
        std::cerr << "读取密码哈希失败或结果被截断\n";
    }

    mysql_stmt_close(stmt);
    return fetched == MYSQL_NO_DATA ? 0 : -1;
}

// 往 chat_messages 插入一条记录，成功返回 true，失败返回 false。
bool appendChatMessage(MYSQL *db,
                       std::string_view username,
                       std::string_view role,
                       std::string_view content)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr)
    {
        std::cerr << mysql_error(db) << '\n';
        return false;
    }

    const std::string sql =
        "INSERT INTO chat_messages (username, role, content) VALUES (?, ?, ?)";

    std::string usernameText(username);
    std::string roleText(role);
    std::string contentText(content);
    unsigned long usernameLen = usernameText.size();
    unsigned long roleLen = roleText.size();
    unsigned long contentLen = contentText.size();

    MYSQL_BIND params[3]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;
    params[0].buffer = usernameText.data();
    params[0].buffer_length = usernameLen;
    params[0].length = &usernameLen;

    params[1].buffer_type = MYSQL_TYPE_STRING;
    params[1].buffer = roleText.data();
    params[1].buffer_length = roleLen;
    params[1].length = &roleLen;

    params[2].buffer_type = MYSQL_TYPE_STRING;
    params[2].buffer = contentText.data();
    params[2].buffer_length = contentLen;
    params[2].length = &contentLen;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "写入聊天记录失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    mysql_stmt_close(stmt);
    return true;
}

// 读取某用户最近 limit 条聊天记录（按从旧到新顺序放进 messages）。
// 查询成功返回 true（0 条也算 true），数据库报错返回 false。
bool loadChatHistory(MYSQL *db,
                     std::string_view username,
                     std::vector<std::pair<std::string, std::string>> &messages,
                     int limit = 20)
{
    messages.clear();

    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr)
    {
        std::cerr << mysql_error(db) << '\n';
        return false;
    }

    const std::string sql =
        "SELECT role, content FROM chat_messages "
        "WHERE username = ? ORDER BY id DESC LIMIT ?";

    std::string usernameText(username);
    unsigned long usernameLen = usernameText.size();

    MYSQL_BIND params[2]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;
    params[0].buffer = usernameText.data();
    params[0].buffer_length = usernameLen;
    params[0].length = &usernameLen;

    params[1].buffer_type = MYSQL_TYPE_LONG;
    params[1].buffer = &limit;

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
    params[1].is_unsigned = false;
    result[1].buffer_length = sizeof(contentBuf);
    result[1].length = &contentLen;

    if (mysql_stmt_bind_result(stmt, result) != 0 ||
        mysql_stmt_store_result(stmt) != 0)
    {
        std::cerr << "绑定聊天记录结果失败：" << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return false;
    }

    while (true)
    {
        const int fetched = mysql_stmt_fetch(stmt);
        if (fetched == MYSQL_NO_DATA)
        {
            break;
        }
        if (fetched != 0 && fetched != MYSQL_DATA_TRUNCATED)
        {
            std::cerr << "读取聊天记录失败：" << mysql_stmt_error(stmt) << '\n';
            mysql_stmt_close(stmt);
            return false;
        }

        std::string role(roleBuf, std::min<unsigned long>(roleLen, sizeof(roleBuf)));
        std::string content;

        if (fetched == MYSQL_DATA_TRUNCATED && contentLen > sizeof(contentBuf))
        {
            // 正文超过 4096 字节，按真实长度扩容再把第 1 列（content）完整取出来
            content.resize(contentLen);
            MYSQL_BIND fullContent{};
            fullContent.buffer_type = MYSQL_TYPE_STRING;
            fullContent.buffer = content.data();
            fullContent.buffer_length = contentLen;
            fullContent.length = &contentLen;
            if (mysql_stmt_fetch_column(stmt, &fullContent, 1, 0) != 0)
            {
                std::cerr << "读取长消息失败：" << mysql_stmt_error(stmt) << '\n';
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
    // SQL 是按 id DESC 倒序取的最新 N 条，这里翻回“从旧到新”
    std::reverse(messages.begin(), messages.end());
    return true;
}

// 键是发给客户端的会话 ID，值是已验证的用户名。
std::unordered_map<std::string, std::string> sessions;

std::string createSession(std::string_view username)
{
    unsigned char randomBytes[32];
    randombytes_buf(randomBytes, sizeof randomBytes);

    char hex[65];
    sodium_bin2hex(hex, sizeof hex, randomBytes, sizeof randomBytes);

    std::string sessionId(hex);
    sessions[sessionId] = std::string(username);
    return sessionId;
}

// 生成 32 位十六进制唯一消息 ID（用于 RabbitMQ 幂等去重）
std::string generateMessageId()
{
    unsigned char randomBytes[16];
    randombytes_buf(randomBytes, sizeof(randomBytes));
    char hex[33];
    sodium_bin2hex(hex, sizeof(hex), randomBytes, sizeof(randomBytes));
    return std::string(hex);
}

// 生产者：把 1 条聊天记录打包成 JSON，持久化投递到 RabbitMQ 的 chat_messages_queue
bool publishChatMessage(std::string_view messageId,
                        std::string_view username,
                        std::string_view role,
                        std::string_view content)
{
    nlohmann::json msg;
    msg["message_id"] = std::string(messageId);
    msg["username"] = std::string(username);
    msg["role"] = std::string(role);
    msg["content"] = std::string(content);
    const std::string payload = msg.dump();

    amqp_connection_state_t mq = amqp_new_connection();
    amqp_socket_t *socket = amqp_tcp_socket_new(mq);
    if (socket == nullptr || amqp_socket_open(socket, "127.0.0.1", 5672) != AMQP_STATUS_OK)
    {
        std::cerr << "[server] 连接 RabbitMQ 失败\n";
        amqp_destroy_connection(mq);
        return false;
    }

    auto cleanup = [&]()
    {
        amqp_channel_close(mq, 1, AMQP_REPLY_SUCCESS);
        amqp_connection_close(mq, AMQP_REPLY_SUCCESS);
        amqp_destroy_connection(mq);
    };

    if (amqp_login(mq, "/", 0, 131072, 0, AMQP_SASL_METHOD_PLAIN, "guest", "guest").reply_type != AMQP_RESPONSE_NORMAL)
    {
        amqp_destroy_connection(mq);
        return false;
    }

    amqp_channel_open(mq, 1);
    if (amqp_get_rpc_reply(mq).reply_type != AMQP_RESPONSE_NORMAL)
    {
        cleanup();
        return false;
    }

    const char *queueName = "chat_messages_queue";
    amqp_queue_declare(mq, 1, amqp_cstring_bytes(queueName),
                       0, /*durable=*/1, 0, 0, amqp_empty_table);
    if (amqp_get_rpc_reply(mq).reply_type != AMQP_RESPONSE_NORMAL)
    {
        cleanup();
        return false;
    }

    // delivery_mode = 2：消息持久化写盘，防止 RabbitMQ 重启丢消息
    amqp_basic_properties_t props{};
    props._flags = AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
    props.content_type = amqp_cstring_bytes("application/json");
    props.delivery_mode = 2;

    const int rc = amqp_basic_publish(
        mq, 1,
        amqp_cstring_bytes(""),        // 默认交换机
        amqp_cstring_bytes(queueName), // routing_key = 队列名
        0, 0, &props,
        amqp_cstring_bytes(payload.c_str()));

    cleanup();
    return rc == AMQP_STATUS_OK;
}

// 自定义函数：收到数据时，由 Muduo 调用
void onMessage(const muduo::net::TcpConnectionPtr &conn,
               muduo::net::Buffer *buffer,
               muduo::Timestamp, MYSQL *db)
{
    if (!conn->connected())
    {
        return;
    }

    // 同一次回调可能收到多条请求。每轮重新查看尚未消费的字节。
    while (true)
    {
        const std::string_view input(buffer->peek(), buffer->readableBytes());
        // 两组 CRLF 标出请求头末尾。头未齐就等下一次回调。
        const auto headerEnd = input.find("\r\n\r\n");

        if (headerEnd == std::string_view::npos)
        {
            return;
        }

        // 请求行示例：GET /users/42 HTTP/1.1，按两个空格拆出三段。
        const auto lineEnd = input.find("\r\n");
        const auto requestLine = input.substr(0, lineEnd);

        const auto firstSpace = requestLine.find(' ');
        if (firstSpace == std::string_view::npos)
        {
            conn->shutdown();
            return;
        }

        const auto secondSpace = requestLine.find(' ', firstSpace + 1);
        if (secondSpace == std::string_view::npos)
        {
            conn->shutdown();
            return;
        }

        const auto method = requestLine.substr(0, firstSpace);
        const auto target = requestLine.substr(firstSpace + 1, secondSpace - firstSpace - 1);
        const auto version = requestLine.substr(secondSpace + 1);
        std::size_t contentLength = 0; // 没有 Content-Length 的普通 GET 按 0 处理

        std::cout << "method=" << method
                  << ", target=" << target
                  << ", version=" << version << std::endl;

        // 保存当前请求带回来的ID
        std::string requestSessionId;

        // 跳过请求行末尾的 CRLF，再逐行读取头字段。
        auto cursor = lineEnd + 2;

        while (cursor < headerEnd)
        {
            const auto end = input.find("\r\n", cursor);
            const auto headerLine = input.substr(cursor, end - cursor);

            const auto colon = headerLine.find(':');
            if (colon == std::string_view::npos || colon == 0)
            {
                conn->shutdown();
                return;
            }

            const auto name = headerLine.substr(0, colon);
            auto value = headerLine.substr(colon + 1);

            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            {
                value.remove_prefix(1);
            }

            // Content-Length 计的是请求正文的字节数，数字必须读完整。
            if (name == "Content-Length")
            {
                const char *begin = value.data();
                const char *endOfValue = begin + value.size();

                const std::from_chars_result result =
                    std::from_chars(begin, endOfValue, contentLength);

                if (result.ec != std::errc{} || result.ptr != endOfValue)
                {
                    const std::string errorResponse =
                        "HTTP/1.1 400 Bad Request\r\n"
                        "Content-Length: 0\r\n"
                        "Connection: close\r\n"
                        "\r\n";

                    conn->send(errorResponse);
                    conn->shutdown();
                    return;
                }
            }

            if (name == "Cookie")
            {
                constexpr std::string_view prefix = "session_id=";
                if (value.substr(0, prefix.size()) == prefix)
                {
                    requestSessionId = std::string(value.substr(prefix.size()));
                }
            }
            else
            {
                std::cout << "header [" << name << "] = [" << value << "]\n";
            }

            cursor = end + 2;
        }

        // 头部和正文全部到齐之前保留原字节，下次回调重新解析。
        const auto bodyStart = headerEnd + 4;
        const auto availableBodyBytes = input.size() - bodyStart;

        if (availableBodyBytes < contentLength)
        {
            return; // 本次回调到此结束，Buffer 里的字节全部保留
        }

        const std::string_view body = input.substr(bodyStart, contentLength);

        std::string cookieHeader;
        // 默认 404，找到路由或查出明确的错误后再替换状态和正文。
        std::string status = "404 Not Found";
        std::string responseBody = "not found";

        if (method == "GET" && target == "/chat")
        {
            status = "200 OK";
            responseBody = showChat();
        }
        else if (method == "POST" && target == "/chat")
        {
            const auto it = sessions.find(requestSessionId);

            if (it == sessions.end())
            {
                status = "401 Unauthorized";
                responseBody = "chat required";
            }
            else
            {
                const std::string &username = it->second;
                std::vector<std::pair<std::string, std::string>> messages;

                if (!loadChatHistory(db, username, messages))
                {
                    status = "500 Internal Server Error";
                    responseBody = "database error";
                }
                else
                {
                    responseBody = submitChat(body, messages, status);

                    if (status == "200 OK")
                    {
                        const std::string userMsgId = generateMessageId();
                        const std::string assistantMsgId = generateMessageId();
                        if (!publishChatMessage(userMsgId, username, "user", body) ||
                            !publishChatMessage(assistantMsgId, username, "assistant", responseBody))
                        {
                            std::cerr << "投递聊天记录到 RabbitMQ 失败\n";
                        }
                    }
                }
            }
        }
        else if (method == "GET" && target.substr(0, 7) == "/users/")
        {
            // 把 /users/ 后面的文本转成整数 ID。这个数字与正文长度无关。
            const std::string_view idText = target.substr(7);
            const char *begin = idText.data();
            const char *endOfValue = begin + idText.size();

            std::size_t userId = 0;
            const std::from_chars_result result =
                std::from_chars(begin, endOfValue, userId);

            if (result.ec != std::errc{} || result.ptr != endOfValue)
            {
                const std::string errorResponse =
                    "HTTP/1.1 400 Bad Request\r\n"
                    "Content-Length: 0\r\n"
                    "Connection: close\r\n"
                    "\r\n";

                conn->send(errorResponse);
                conn->shutdown();
                return;
            }
            std::string name;
            // lookup 表示查询状态，name 仅在查到时提供响应正文。
            const int lookup = findUser(db, userId, name);

            if (lookup == 1)
            {
                status = "200 OK";
                responseBody = name;
            }
            else if (lookup == -1)
            {
                status = "500 Internal Server Error";
                responseBody = "database error";
            }
        }
        else if (method == "POST" && target == "/login")
        {
            const auto separator = body.find('&');

            const std::string_view usernameField = body.substr(0, separator);
            const std::string_view passwordField =
                separator == std::string_view::npos
                    ? std::string_view{}
                    : body.substr(separator + 1);

            constexpr std::string_view usernamePrefix = "username=";
            constexpr std::string_view passwordPrefix = "password=";

            if (usernameField.substr(0, usernamePrefix.size()) != usernamePrefix ||
                passwordField.substr(0, passwordPrefix.size()) != passwordPrefix ||
                usernameField.size() == usernamePrefix.size() ||
                passwordField.size() == passwordPrefix.size() ||
                passwordField.find('&') != std::string_view::npos)
            {
                status = "400 Bad Request";
                responseBody = "invalid login form";
            }
            else
            {
                const std::string_view username = usernameField.substr(usernamePrefix.size());
                const std::string_view password = passwordField.substr(passwordPrefix.size());

                // 在这里按 username 查账号，并验证 password。
                std::string storedHash;
                const int lookup = findPasswordHash(db, username, storedHash);

                std::cerr << "login lookup=" << lookup << '\n';

                if (lookup == -1)
                {
                    status = "500 Internal Server Error";
                    responseBody = "database error";
                }
                else if (lookup == 0 ||
                         crypto_pwhash_str_verify(storedHash.c_str(),
                                                  password.data(),
                                                  password.size()) != 0)
                {
                    status = "401 Unauthorized";
                    responseBody = "invalid username or password";
                }
                else
                {
                    status = "200 OK";
                    responseBody = "password verified";

                    const std::string sessionId = createSession(username);
                    cookieHeader = "Set-Cookie: session_id=" + sessionId + "; Path=/; HttpOnly\r\n";
                }
            }
        }
        else if (method == "GET" && target == "/me")
        {
            const auto it = sessions.find(requestSessionId);

            if (it == sessions.end())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                status = "200 OK";
                responseBody = it->second;
            }
        }
        else if (method == "POST" && target == "/logout")
        {
            sessions.erase(requestSessionId);
            cookieHeader = "Set-Cookie: session_id=; Path=/; Max-Age=0; HttpOnly\r\n";

            status = "200 OK";
            responseBody = "logged out";
        }

        // 路由已用完借用 Buffer 的视图，现在只消费当前这一条请求。
        buffer->retrieve(bodyStart + contentLength);

        // 响应的 Content-Length 单独按 responseBody 的字节数计算。
        const std::string response =
            "HTTP/1.1 " + status + "\r\n" +
            "Content-Type: text/plain\r\n" +
            "Content-Length: " + std::to_string(responseBody.size()) + "\r\n" +
            cookieHeader +
            "\r\n" +
            responseBody;

        conn->send(response);
    }
}

int main()
{
    if (sodium_init() < 0)
    {
        std::cerr << "初始化 libsodium 失败\n";
        return 1;
    }

    // 启动时从环境变量读取数据库密码，交给 MySQL 客户端库登录。
    const char *password = std::getenv("CPP_DB_PASSWORD");
    if (password == nullptr)
    {
        std::cerr << "请先设置 CPP_DB_PASSWORD\n";
        return 1;
    }

    MYSQL *db = mysql_init(nullptr);
    if (db == nullptr)
    {
        std::cerr << "初始化 MySQL 客户端失败\n";
        return 1;
    }

    if (mysql_real_connect(db, "localhost", "cpp_reader", password,
                           "cpp_learning", 0, nullptr, 0) == nullptr)
    {
        std::cerr << "连接 MySQL 失败：" << mysql_error(db) << '\n';
        mysql_close(db);
        return 1;
    }

    // MySQL 已就绪后才启动 HTTP 监听。
    muduo::net::EventLoop loop;
    muduo::net::InetAddress address("127.0.0.1", 9000);
    muduo::net::TcpServer server(&loop, address, "EchoServer");

    // Muduo 提供连接、缓冲区和时间。lambda 捕获 db 并补成第四个参数。
    server.setConnectionCallback(onConnection);
    server.setMessageCallback([db](const muduo::net::TcpConnectionPtr &conn,
                                   muduo::net::Buffer *buffer,
                                   muduo::Timestamp time)
                              { onMessage(conn, buffer, time, db); });

    server.start();

    std::cout << "server started at 127.0.0.1:9000"
              << std::endl;

    loop.loop();
    // 事件循环退出后关闭数据库连接。
    mysql_close(db);
}
