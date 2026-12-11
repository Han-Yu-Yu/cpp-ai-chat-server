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

bool checkAmqpReply(const amqp_rpc_reply_t &reply, const char *step)
{
    if (reply.reply_type == AMQP_RESPONSE_NORMAL) return true;
    std::cerr << "[chat_worker] " << step << " 失败, reply_type=" << reply.reply_type << '\n';
    return false;
}

int insertChatMessageIdempotent(MYSQL *db,
                                std::string_view messageId,
                                long long conversationId,
                                std::string_view username,
                                std::string_view role,
                                std::string_view content)
{
    MYSQL_STMT *stmt = mysql_stmt_init(db);
    if (stmt == nullptr) return -1;

    const std::string sql =
        "INSERT IGNORE INTO chat_messages "
        "(message_id, conversation_id, username, role, content) "
        "VALUES (?, ?, ?, ?, ?)";

    std::string idText(messageId), userText(username), roleText(role), contentText(content);
    unsigned long idLen = idText.size(), userLen = userText.size(),
                  roleLen = roleText.size(), contentLen = contentText.size();

    MYSQL_BIND params[5]{};
    params[0].buffer_type = MYSQL_TYPE_STRING;   params[0].buffer = idText.data();      params[0].buffer_length = idLen;      params[0].length = &idLen;
    params[1].buffer_type = MYSQL_TYPE_LONGLONG; params[1].buffer = &conversationId;    params[1].is_unsigned = false;
    params[2].buffer_type = MYSQL_TYPE_STRING;   params[2].buffer = userText.data();    params[2].buffer_length = userLen;    params[2].length = &userLen;
    params[3].buffer_type = MYSQL_TYPE_STRING;   params[3].buffer = roleText.data();    params[3].buffer_length = roleLen;    params[3].length = &roleLen;
    params[4].buffer_type = MYSQL_TYPE_STRING;   params[4].buffer = contentText.data(); params[4].buffer_length = contentLen; params[4].length = &contentLen;

    if (mysql_stmt_prepare(stmt, sql.c_str(), sql.size()) != 0 ||
        mysql_stmt_bind_param(stmt, params) != 0 ||
        mysql_stmt_execute(stmt) != 0)
    {
        std::cerr << "[chat_worker] 写入 MySQL 失败: " << mysql_stmt_error(stmt) << '\n';
        mysql_stmt_close(stmt);
        return -1;
    }

    const my_ulonglong affected = mysql_stmt_affected_rows(stmt);
    mysql_stmt_close(stmt);
    return affected > 0 ? 1 : 0;
}

int main()
{
    const char *password = std::getenv("CPP_DB_PASSWORD");
    if (password == nullptr) { std::cerr << "[chat_worker] 请先设置 CPP_DB_PASSWORD\n"; return 1; }

    MYSQL *db = mysql_init(nullptr);
    if (db == nullptr || mysql_real_connect(db, "localhost", "cpp_reader", password, "cpp_learning", 0, nullptr, 0) == nullptr)
    {
        std::cerr << "[chat_worker] 连接 MySQL 失败\n";
        if (db) mysql_close(db);
        return 1;
    }

    amqp_connection_state_t mq = amqp_new_connection();
    amqp_socket_t *socket = amqp_tcp_socket_new(mq);
    if (socket == nullptr || amqp_socket_open(socket, "127.0.0.1", 5672) != AMQP_STATUS_OK)
    {
        std::cerr << "[chat_worker] 连接 RabbitMQ 失败\n";
        mysql_close(db);
        return 1;
    }

    if (!checkAmqpReply(amqp_login(mq, "/", 0, 131072, 0, AMQP_SASL_METHOD_PLAIN, "guest", "guest"), "login")) { mysql_close(db); return 1; }
    amqp_channel_open(mq, 1);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "channel_open")) { mysql_close(db); return 1; }

    const char *queueName = "chat_messages_queue";
    amqp_queue_declare(mq, 1, amqp_cstring_bytes(queueName), 0, /*durable=*/1, 0, 0, amqp_empty_table);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "queue_declare")) { mysql_close(db); return 1; }

    amqp_basic_qos(mq, 1, 0, 1, 0);
    amqp_basic_consume(mq, 1, amqp_cstring_bytes(queueName), amqp_empty_bytes, 0, /*no_ack=*/0, 0, amqp_empty_table);
    if (!checkAmqpReply(amqp_get_rpc_reply(mq), "basic_consume")) { mysql_close(db); return 1; }

    std::cout << "[chat_worker] 已启动，等待队列 " << queueName << " 的消息...\n";

    while (true)
    {
        amqp_maybe_release_buffers(mq);
        amqp_envelope_t envelope{};
        const amqp_rpc_reply_t res = amqp_consume_message(mq, &envelope, nullptr, 0);
        if (res.reply_type != AMQP_RESPONSE_NORMAL) break;

        const std::string body(static_cast<const char *>(envelope.message.body.bytes), envelope.message.body.len);
        try
        {
            const auto j = nlohmann::json::parse(body);
            const std::string messageId = j.at("message_id").get<std::string>();
            const long long conversationId = j.value("conversation_id", 0LL);
            const std::string username = j.at("username").get<std::string>();
            const std::string role = j.at("role").get<std::string>();
            const std::string content = j.at("content").get<std::string>();

            const int inserted = insertChatMessageIdempotent(db, messageId, conversationId, username, role, content);
            if (inserted >= 0)
            {
                amqp_basic_ack(mq, 1, envelope.delivery_tag, 0);
                std::cout << "[chat_worker] " << (inserted == 1 ? "已入库" : "重复跳过(幂等)")
                          << " conv=" << conversationId << " message_id=" << messageId
                          << " user=" << username << " role=" << role << '\n';
            }
            else
            {
                amqp_basic_nack(mq, 1, envelope.delivery_tag, 0, /*requeue=*/1);
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
        }
        catch (const std::exception &e)
        {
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
