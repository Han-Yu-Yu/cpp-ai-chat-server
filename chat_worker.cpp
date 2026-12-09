#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#include <mysql.h>
#include <nlohmann/json.hpp>
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>

// 检查 RabbitMQ RPC 调用是否成功（比如 login / channel_open / queue_declare）。
bool checkAmqpReply(const amqp_rpc_reply_t &reply, const char *step)
{
    if (reply.reply_type == AMQP_RESPONSE_NORMAL)
    {
        return true;
    }
    std::cerr << "[chat_worker] " << step
              << " 失败, reply_type=" << reply.reply_type << '\n';
    return false;
}

// 幂等写入 1 条聊天记录：
// 返回 1 = 新插入成功；0 = message_id 已存在被 INSERT IGNORE 跳过；-1 = 数据库报错。
int insertChatMessageIdempotent(MYSQL *db,
                                std::string_view messageId,
                                std::string_view username,
                                std::string_view role,
                                std::string_view content)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr)
    {
        std::cerr << "[chat_worker] mysql_stmt_init 失败: " << mysql_error(db) << '\n';
        return -1;
    }

    const std::string sql =
        "INSERT IGNORE INTO chat_messages (message_id, username, role, content) "
        "VALUES (?, ?, ?, ?)";

    std::string idText(messageId);
    std::string userText(username);
    std::string roleText(role);
    std::string contentText(content);
    unsigned long idLen = idText.size();
    unsigned long userLen = userText.size();
    unsigned long roleLen = roleText.size();
    unsigned long contentLen = contentText.size();

    MYSQL_BIND params[4]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;
    params[0].buffer = idText.data();
    params[0].buffer_length = idLen;
    params[0].length = &idLen;

    params[1].buffer_type = MYSQL_TYPE_STRING;
    params[1].buffer = userText.data();
    params[1].buffer_length = userLen;
    params[1].length = &userLen;

    params[2].buffer_type = MYSQL_TYPE_STRING;
    params[2].buffer = roleText.data();
    params[2].buffer_length = roleLen;
    params[2].length = &roleLen;

    params[3].buffer_type = MYSQL_TYPE_STRING;
    params[3].buffer = contentText.data();
    params[3].buffer_length = contentLen;
    params[3].length = &contentLen;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "[chat_worker] 写入 MySQL 失败: " << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return -1;
    }

    // affected_rows == 1 表示新插成功；== 0 表示唯一索引冲突被 IGNORE 跳过（幂等）
    const my_ulonglong affected = mysql_stmt_affected_rows(stmt);
    mysql_stmt_close(stmt);
    return affected > 0 ? 1 : 0;
}

int main()
{
    // 1. 连接 MySQL（沿用 server 的连库方式）
    const char *password = std::getenv("CPP_DB_PASSWORD");
    if (password == nullptr)
    {
        std::cerr << "[chat_worker] 请先设置 CPP_DB_PASSWORD\n";
        return 1;
    }

    MYSQL *db = mysql_init(nullptr);
    if (db == nullptr ||
        mysql_real_connect(db, "localhost", "cpp_reader", password,
                           "cpp_learning", 0, nullptr, 0) == nullptr)
    {
        std::cerr << "[chat_worker] 连接 MySQL 失败: "
                  << (db ? mysql_error(db) : "mysql_init failed") << '\n';
        if (db)
            mysql_close(db);
        return 1;
    }

    // 2. 连接 RabbitMQ（固定 6 步）
    amqp_connection_state_t mq = amqp_new_connection();
    amqp_socket_t *socket = amqp_tcp_socket_new(mq);
    if (socket == nullptr || amqp_socket_open(socket, "127.0.0.1", 5672) != AMQP_STATUS_OK)
    {
        std::cerr << "[chat_worker] 连接 RabbitMQ 127.0.0.1:5672 失败\n";
        mysql_close(db);
        return 1;
    }

    if (!checkAmqpReply(amqp_login(mq, "/", 0, 131072, 0,
                                   AMQP_SASL_METHOD_PLAIN, "guest", "guest"),
                        "login"))
    {
        mysql_close(db);
        return 1;
    }

    amqp_channel_open(mq, 1);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "channel_open"))
    {
        mysql_close(db);
        return 1;
    }

    const char *queueName = "chat_messages_queue";
    // durable = 1：队列持久化，RabbitMQ 重启后队列仍在
    amqp_queue_declare(mq, 1, amqp_cstring_bytes(queueName),
                       0, /*durable=*/1, 0, 0, amqp_empty_table);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "queue_declare"))
    {
        mysql_close(db);
        return 1;
    }

    // 每次只预取 1 条消息，处理完并 ACK 后再拿下一条
    amqp_basic_qos(mq, 1, 0, 1, 0);
    // no_ack = 0：开启手动 ACK，写库成功后由代码显式调用 amqp_basic_ack
    amqp_basic_consume(mq, 1, amqp_cstring_bytes(queueName),
                       amqp_empty_bytes, 0, /*no_ack=*/0, 0, amqp_empty_table);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "basic_consume"))
    {
        mysql_close(db);
        return 1;
    }

    std::cout << "[chat_worker] 已启动，等待队列 " << queueName << " 的消息...\n";

    // 3. 持续消费主循环
    while (true)
    {
        amqp_maybe_release_buffers(mq);
        amqp_envelope_t envelope{};
        const amqp_rpc_reply_t res = amqp_consume_message(mq, &envelope, nullptr, 0);
        if (res.reply_type != AMQP_RESPONSE_NORMAL)
        {
            std::cerr << "[chat_worker] 接收消息异常退出, reply_type="
                      << res.reply_type << '\n';
            break;
        }

        const std::string body(static_cast<const char *>(envelope.message.body.bytes),
                               envelope.message.body.len);

        try
        {
            const auto j = nlohmann::json::parse(body);
            const std::string messageId = j.at("message_id").get<std::string>();
            const std::string username = j.at("username").get<std::string>();
            const std::string role = j.at("role").get<std::string>();
            const std::string content = j.at("content").get<std::string>();

            const int inserted = insertChatMessageIdempotent(
                db, messageId, username, role, content);

            if (inserted >= 0)
            {
                // 1=新写入，0=重复跳过；两种情况都算处理完毕，发手动 ACK 删除队列消息
                amqp_basic_ack(mq, 1, envelope.delivery_tag, 0);
                std::cout << "[chat_worker] "
                          << (inserted == 1 ? "已入库" : "重复跳过(幂等)")
                          << " message_id=" << messageId
                          << " user=" << username
                          << " role=" << role << '\n';
            }
            else
            {
                // 数据库暂时出错：NACK 并 requeue=1 放回队列，稍后重试
                amqp_basic_nack(mq, 1, envelope.delivery_tag, 0, /*requeue=*/1);
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }
        catch (const std::exception &e)
        {
            // JSON 格式非法：丢弃（requeue=0），避免坏消息无限循环卡死队列
            std::cerr << "[chat_worker] 非法消息已丢弃: " << e.what() << '\n';
            amqp_basic_nack(mq, 1, envelope.delivery_tag, 0, /*requeue=*/0);
        }

        amqp_destroy_envelope(&envelope);
    }

    amqp_channel_close(mq, 1, AMQP_REPLY_SUCCESS);
    amqp_connection_close(mq, AMQP_REPLY_SUCCESS);
    amqp_destroy_connection(mq);
    mysql_close(db);
    return 0;
}