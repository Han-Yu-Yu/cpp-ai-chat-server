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
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_set>
#include <chrono>
#include <memory>

#include "db.h"
#include "llm.h"
#include "mq.h"
#include "thread_pool.h"
#include "ai_strategy.h"
#include "tool_registry.h"
#include "rag_kb.h"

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

class SessionStore
{
public:
    // 写操作：生成新 session 并写入表（独占写锁）
    std::string create(std::string_view username)
    {
        // 随机数生成不碰共享表，放在锁外面做，缩短持锁时间
        unsigned char randomBytes[32];
        randombytes_buf(randomBytes, sizeof randomBytes);

        char hex[65];
        sodium_bin2hex(hex, sizeof hex, randomBytes, sizeof randomBytes);
        std::string sessionId(hex);

        {
            std::unique_lock<std::shared_mutex> lock(mu_);
            sessions_[sessionId] = std::string(username);
        }
        return sessionId;
    }

    // 读操作：查用户名并按值拷贝返回，查不到返回 ""（共享读锁）
    std::string find(const std::string &sessionId) const
    {
        std::shared_lock<std::shared_mutex> lock(mu_);
        const auto it = sessions_.find(sessionId);
        if (it == sessions_.end())
        {
            return "";
        }
        return it->second;
    }

    // 写操作：撤销 session（独占写锁）
    void erase(const std::string &sessionId)
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        sessions_.erase(sessionId);
    }

private:
    // mutable 允许在 const 成员函数 find() 里上读锁
    mutable std::shared_mutex mu_;
    std::unordered_map<std::string, std::string> sessions_;
};

SessionStore sessionStore;

// RAII 包装：线程退出时析构函数自动关闭本线程的 MySQL 连接
struct ThreadLocalDb
{
    MYSQL *conn = nullptr;
    ~ThreadLocalDb()
    {
        if (conn != nullptr)
        {
            mysql_close(conn);
        }
    }
};

// 每条 I/O 线程首次查库时建立 1 条自己专属的 MySQL 长连接，后续复用
MYSQL *getThreadDb(const char *dbPassword)
{
    thread_local ThreadLocalDb holder;
    if (holder.conn == nullptr)
    {
        MYSQL *conn = mysql_init(nullptr);
        if (conn == nullptr)
        {
            return nullptr;
        }
        if (mysql_real_connect(conn, "localhost", "cpp_reader",
                               dbPassword, "cpp_learning", 3306, nullptr, 0) == nullptr)
        {
            std::cerr << "[db] thread " << std::this_thread::get_id()
                      << " connect failed: " << mysql_error(conn) << '\n';
            mysql_close(conn);
            return nullptr;
        }
        holder.conn = conn;
        std::cout << "[db] thread " << std::this_thread::get_id()
                  << " connected to MySQL\n";
    }
    return holder.conn;
}

class ActiveConversations
{
public:
    // 尝试占用 convId：成功返回 true；该会话正在处理中返回 false
    bool tryAcquire(long long convId)
    {
        std::lock_guard<std::mutex> lock(mu_);
        return active_.insert(convId).second;
    }

    // 释放 convId
    void release(long long convId)
    {
        std::lock_guard<std::mutex> lock(mu_);
        active_.erase(convId);
    }

private:
    std::mutex mu_;
    std::unordered_set<long long> active_;
};

class ConversationGuard
{
public:
    ConversationGuard(ActiveConversations &tracker, long long convId)
        : tracker_(tracker), convId_(convId), acquired_(tracker.tryAcquire(convId))
    {
    }

    ~ConversationGuard()
    {
        if (acquired_)
        {
            tracker_.release(convId_);
        }
    }

    // 禁止拷贝，防止同一个守卫被析构两次
    ConversationGuard(const ConversationGuard &) = delete;
    ConversationGuard &operator=(const ConversationGuard &) = delete;

    bool acquired() const { return acquired_; }

private:
    ActiveConversations &tracker_;
    long long convId_;
    bool acquired_;
};

ActiveConversations activeConversations;

void safeSendResponse(std::weak_ptr<muduo::net::TcpConnection> weakConn,
                      std::string response)
{
    auto conn = weakConn.lock();
    if (!conn)
    {
        std::cout << "[conn] connection already destroyed, drop response ("
                  << response.size() << " bytes)\n";
        return;
    }

    conn->getLoop()->runInLoop(
        [conn, resp = std::move(response)]()
        {
            if (!conn->connected())
            {
                std::cout << "[conn] " << conn->name()
                          << " already disconnected, drop response ("
                          << resp.size() << " bytes)\n";
                return;
            }
            conn->send(resp);
        });
}

const char *gDbPassword = nullptr;
std::unique_ptr<BoundedThreadPool> gChatPool;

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
        std::string requestModel = "deepseek";
        bool enableTools = false;
        bool enableRag = false; // 不传 X-Model 时默认用 deepseek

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
            else if (name == "X-Model")
            {
                requestModel = std::string(value);
            }
            else if (name == "X-Enable-Tools")
            {
                enableTools = (value == "1" || value == "true");
            }
            else if (name == "X-Enable-Rag")
            {
                enableRag = (value == "1" || value == "true");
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
        else if (method == "GET" && target == "/models")
        {
            status = "200 OK";
            nlohmann::json arr = StrategyFactory::instance().listNames();
            responseBody = arr.dump();
        }
        else if (method == "GET" && target == "/tools")
        {
            status = "200 OK";
            responseBody = ToolRegistry::instance().listToolsJson().dump();
        }
        else if (method == "GET" && target == "/kb")
        {
            status = "200 OK";
            responseBody = KnowledgeBase::instance().listJson().dump();
        }
        else if (method == "POST" && target == "/kb")
        {
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else if (body.empty())
            {
                status = "400 Bad Request";
                responseBody = "empty knowledge content";
            }
            else
            {
                const auto bar = body.find('|');
                std::string title = "未命名文档";
                std::string content(body);
                if (bar != std::string_view::npos)
                {
                    title = std::string(body.substr(0, bar));
                    content = std::string(body.substr(bar + 1));
                }
                const long long docId = KnowledgeBase::instance().addDoc(title, content);
                status = "200 OK";
                nlohmann::json resp = {{"doc_id", docId}, {"title", title}};
                responseBody = resp.dump();
            }
        }
        else if (method == "GET" && target == "/slow_async")
        {
            // 先消费当前请求的缓冲区字节，再交给后台线程 1 秒后跨线程回发
            buffer->retrieve(bodyStart + contentLength);

            std::weak_ptr<muduo::net::TcpConnection> weakConn = conn;
            std::thread([weakConn]()
                        {
             std::this_thread::sleep_for(std::chrono::seconds(1));
             const std::string asyncResp =
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: text/plain\r\n"
                 "Content-Length: 10\r\n"
                 "\r\n"
                 "async done";
             safeSendResponse(weakConn, asyncResp); })
                .detach();

            continue; // 响应交给后台线程异步发，跳过下面同步发送
        }
        else if (method == "POST" && target == "/chat")
        {
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
            {
                status = "401 Unauthorized";
                responseBody = "chat required";
            }
            else
            {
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
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                long long newId = 0;
                const std::string_view title = body.empty() ? "新对话" : body;
                if (!createConversation(db, username, title, newId))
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
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                std::vector<std::pair<long long, std::string>> convs;
                if (!listConversations(db, username, convs)) // 原来是 it->second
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
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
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
                        auto strategy = StrategyFactory::instance().create(requestModel);
                        if (!strategy)
                        {
                            status = "400 Bad Request";
                            responseBody = "unsupported model: " + requestModel;
                        }
                        else if (!activeConversations.tryAcquire(convId))
                        {
                            status = "409 Conflict";
                            responseBody = "conversation busy";
                        }
                        else
                        {
                            // 注意：body 是指向 Muduo Buffer 的 string_view，必须拷贝成 string 再交给后台线程
                            std::string question(body);
                            std::string user = username;
                            std::weak_ptr<muduo::net::TcpConnection> weakConn = conn;

                            const bool submitted = gChatPool->trySubmit(
                                [weakConn, convId, strategy, enableTools, enableRag, user = std::move(user), question = std::move(question)]()
                                {
                                    // Worker 线程结束时自动释放 convId（RAII）
                                    struct ReleaseGuard
                                    {
                                        long long id;
                                        ~ReleaseGuard() { activeConversations.release(id); }
                                    } releaseGuard{convId};

                                    std::string asyncStatus = "500 Internal Server Error";
                                    std::string asyncBody = "database error";

                                    MYSQL *workerDb = getThreadDb(gDbPassword);
                                    if (workerDb != nullptr)
                                    {
                                        std::string summaryText;
                                        long long upToId = 0;
                                        int summarizedCount = 0;
                                        std::vector<std::pair<std::string, std::string>> messages;

                                        if (loadConversationSummary(workerDb, convId, summaryText, upToId, summarizedCount) &&
                                            loadChatHistory(workerDb, convId, messages, 20, upToId))
                                        {
                                            std::cout << "[chat-worker-pool] conv=" << convId
                                                      << " model=" << strategy->name()
                                                      << " summarized_up_to_id=" << upToId
                                                      << " summarized_count=" << summarizedCount
                                                      << " recent_msgs=" << messages.size() << '\n';

                                            std::string effectiveSummary = summaryText;
                                            bool ragBlocked = false;
                                            if (enableRag)
                                            {
                                                const auto hits = KnowledgeBase::instance().search(question, 3);
                                                std::cout << "[rag] conv=" << convId << " hits=" << hits.size() << '\n';
                                                if (hits.empty())
                                                {
                                                    asyncStatus = "200 OK";
                                                    asyncBody = "知识库中未检索到与该问题相关的资料，为避免编造已拒绝回答。";
                                                    ragBlocked = true;
                                                }
                                                else
                                                {
                                                    effectiveSummary = buildRagPrompt(hits) + (summaryText.empty() ? "" : ("\n对话早期摘要：\n" + summaryText));
                                                }
                                            }
                                            if (!ragBlocked)
                                            {
                                                asyncBody = enableTools
                                                                ? runChatWithTools(*strategy, question, messages, asyncStatus, effectiveSummary)
                                                                : strategy->chat(question, messages, asyncStatus, effectiveSummary);
                                            }
                                            if (asyncStatus == "200 OK")
                                            {
                                                const std::string userMsgId = generateMessageId();
                                                const std::string assistantMsgId = generateMessageId();
                                                if (!publishChatMessage(userMsgId, convId, user, "user", question) ||
                                                    !publishChatMessage(assistantMsgId, convId, user, "assistant", asyncBody))
                                                {
                                                    std::cerr << "投递聊天记录到 RabbitMQ 失败\n";
                                                }
                                            }
                                        }
                                    }

                                    const std::string asyncResponse =
                                        "HTTP/1.1 " + asyncStatus + "\r\n" +
                                        "Content-Type: text/plain\r\n" +
                                        "Content-Length: " + std::to_string(asyncBody.size()) + "\r\n" +
                                        "\r\n" +
                                        asyncBody;

                                    safeSendResponse(weakConn, asyncResponse);
                                });

                            if (!submitted)
                            {
                                // 队列满：立刻释放 convId 并秒回 503 背压
                                activeConversations.release(convId);
                                status = "503 Service Unavailable";
                                responseBody = "server busy, please retry later";
                            }
                            else
                            {
                                // 已成功交给后厨：I/O 线程消费完本条请求，立刻脱身去服务别的请求
                                buffer->retrieve(bodyStart + contentLength);
                                continue;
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

                    const std::string sessionId = sessionStore.create(username);
                    cookieHeader = "Set-Cookie: session_id=" + sessionId + "; Path=/; HttpOnly\r\n";
                }
            }
        }
        else if (method == "GET" && target == "/me")
        {
            const std::string username = sessionStore.find(requestSessionId);
            if (username.empty())
            {
                status = "401 Unauthorized";
                responseBody = "login required";
            }
            else
            {
                status = "200 OK";
                responseBody = username;
            }
        }
        else if (method == "POST" && target == "/logout")
        {
            sessionStore.erase(requestSessionId);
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

        safeSendResponse(conn, response);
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
    // 启动自检通过后，主线程这条连接可以关掉（或者留到退出前关），
    // 后面 4 条 I/O 线程各自通过 getThreadDb(dbPassword) 用自己的连接。

    server.setMessageCallback(
        [password](const muduo::net::TcpConnectionPtr &conn,
                   muduo::net::Buffer *buffer,
                   muduo::Timestamp receiveTime)
        {
            MYSQL *threadDb = getThreadDb(password);
            if (threadDb == nullptr)
            {
                const std::string err =
                    "HTTP/1.1 500 Internal Server Error\r\n"
                    "Content-Length: 14\r\n"
                    "Connection: close\r\n"
                    "\r\n"
                    "database error";
                conn->send(err);
                conn->shutdown();
                return;
            }
            onMessage(conn, buffer, receiveTime, threadDb);
        });

    gDbPassword = password;
    std::size_t maxQueue = 16;
    if (const char *envQ = std::getenv("CHAT_POOL_MAX_QUEUE"))
    {
        maxQueue = static_cast<std::size_t>(std::strtoull(envQ, nullptr, 10));
    }
    registerDefaultStrategies();
    registerDefaultTools();
    gChatPool = std::make_unique<BoundedThreadPool>(4, maxQueue);
    std::cout << "[pool] started with 4 workers, max_queue=" << maxQueue << '\n';

    server.setThreadNum(4); // 开启 4 条 I/O 子线程（主从 Reactor）
    server.start();

    std::cout << "server started at 127.0.0.1:9000"
              << std::endl;

    loop.loop();
    gChatPool.reset();
    // 事件循环退出后关闭数据库连接。
    mysql_close(db);
}
