#include "mq.h"

#include <iostream>
#include <nlohmann/json.hpp>
#include <rabbitmq-c/amqp.h>
#include <rabbitmq-c/tcp_socket.h>
#include <sodium.h>

std::string generateMessageId()
{
    unsigned char randomBytes[16];
    randombytes_buf(randomBytes, sizeof(randomBytes));
    char hex[33];
    sodium_bin2hex(hex, sizeof(hex), randomBytes, sizeof(randomBytes));
    return std::string(hex);
}

bool publishChatMessage(std::string_view messageId,
                        long long conversationId,
                        std::string_view username,
                        std::string_view role,
                        std::string_view content)
{
    nlohmann::json msg;
    msg["message_id"] = std::string(messageId);
    msg["conversation_id"] = conversationId;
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

    auto cleanup = [&]() {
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
    if (amqp_get_rpc_reply(mq).reply_type != AMQP_RESPONSE_NORMAL) { cleanup(); return false; }

    const char *queueName = "chat_messages_queue";
    amqp_queue_declare(mq, 1, amqp_cstring_bytes(queueName), 0, /*durable=*/1, 0, 0, amqp_empty_table);
    if (amqp_get_rpc_reply(mq).reply_type != AMQP_RESPONSE_NORMAL) { cleanup(); return false; }

    amqp_basic_properties_t props{};
    props._flags = AMQP_BASIC_CONTENT_TYPE_FLAG | AMQP_BASIC_DELIVERY_MODE_FLAG;
    props.content_type = amqp_cstring_bytes("application/json");
    props.delivery_mode = 2;

    const int rc = amqp_basic_publish(
        mq, 1, amqp_cstring_bytes(""), amqp_cstring_bytes(queueName),
        0, 0, &props, amqp_cstring_bytes(payload.c_str()));

    cleanup();
    return rc == AMQP_STATUS_OK;
}
