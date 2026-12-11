#pragma once

#include <string>
#include <string_view>

std::string generateMessageId();

bool publishChatMessage(std::string_view messageId,
                        long long conversationId,
                        std::string_view username,
                        std::string_view role,
                        std::string_view content);
