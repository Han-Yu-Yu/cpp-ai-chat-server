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

#include "db.h"
#include "llm.h"
#include "mq.h"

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

                if (!loadChatHistory(db, 0LL, messages))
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
                        if (!publishChatMessage(userMsgId, 0LL, username, "user", body) ||
                            !publishChatMessage(assistantMsgId, 0LL, username, "assistant", responseBody))
                        {
                            std::cerr << "投递聊天记录到 RabbitMQ 失败\n";
                        }
                    }
                }
            }
        }
        else if (method == "POST" && target == "/conversations")
        {
            const auto it = sessions.find(requestSessionId);
            if (it == sessions.end())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                long long newId = 0;
                const std::string_view title = body.empty() ? "新对话" : body;
                if (!createConversation(db, it->second, title, newId))
                {
                    status = "500 Internal Server Error";
                    responseBody = "database error";
                }
                else
                {
                    status = "200 OK";
                    nlohmann::json resp;
                    resp["conversation_id"] = newId;
                    resp["title"] = std::string(title);
                    responseBody = resp.dump();
                }
            }
        }
        else if (method == "GET" && target == "/conversations")
        {
            const auto it = sessions.find(requestSessionId);
            if (it == sessions.end())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                std::vector<std::pair<long long, std::string>> convs;
                if (!listConversations(db, it->second, convs))
                {
                    status = "500 Internal Server Error";
                    responseBody = "database error";
                }
                else
                {
                    status = "200 OK";
                    nlohmann::json arr = nlohmann::json::array();
                    for (const auto &[id, title] : convs)
                    {
                        arr.push_back({{"conversation_id", id}, {"title", title}});
                    }
                    responseBody = arr.dump();
                }
            }
        }
        else if (method == "POST" &&
                 target.size() > 20 &&
                 target.substr(0, 15) == "/conversations/" &&
                 target.substr(target.size() - 5) == "/chat")
        {
            const auto it = sessions.find(requestSessionId);
            if (it == sessions.end())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                const std::string_view idText = target.substr(15, target.size() - 20);
                long long convId = 0;
                const auto parsed = std::from_chars(idText.data(), idText.data() + idText.size(), convId);
                if (parsed.ec != std::errc{} || parsed.ptr != idText.data() + idText.size() || convId <= 0)
                {
                    status = "400 Bad Request";
                    responseBody = "invalid conversation id";
                }
                else
                {
                    const std::string &username = it->second;
                    const int ownerCheck = checkConversationOwner(db, convId, username);
                    if (ownerCheck == -1)
                    {
                        status = "500 Internal Server Error";
                        responseBody = "database error";
                    }
                    else if (ownerCheck == 0)
                    {
                        status = "404 Not Found";
                        responseBody = "conversation not found";
                    }
                    else if (ownerCheck == -2)
                    {
                        status = "403 Forbidden";
                        responseBody = "forbidden";
                    }
                    else
                    {
                        std::string summaryText;
                        long long upToId = 0;
                        int summarizedCount = 0;
                        std::vector<std::pair<std::string, std::string>> messages;

                        if (!loadConversationSummary(db, convId, summaryText, upToId, summarizedCount) ||
                            !loadChatHistory(db, convId, messages, 20, upToId))
                        {
                            status = "500 Internal Server Error";
                            responseBody = "database error";
                        }
                        else
                        {
                            std::cout << "[chat] conv=" << convId
                                      << " summarized_up_to_id=" << upToId
                                      << " summarized_count=" << summarizedCount
                                      << " recent_msgs=" << messages.size() << '\n';

                            responseBody = submitChat(body, messages, status, summaryText);
                            if (status == "200 OK")
                            {
                                const std::string userMsgId = generateMessageId();
                                const std::string assistantMsgId = generateMessageId();
                                if (!publishChatMessage(userMsgId, convId, username, "user", body) ||
                                    !publishChatMessage(assistantMsgId, convId, username, "assistant", responseBody))
                                {
                                    std::cerr << "投递聊天记录到 RabbitMQ 失败\n";
                                }
                            }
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
