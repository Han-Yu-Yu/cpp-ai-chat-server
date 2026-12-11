#pragma once

#include <mysql.h>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

int findUser(MYSQL *db, unsigned long long userId, std::string &name);
int findPasswordHash(MYSQL *db, std::string_view username, std::string &hash);

bool loadChatHistory(MYSQL *db,
                     long long conversationId,
                     std::vector<std::pair<std::string, std::string>> &messages,
                     int limit = 20,
                     long long afterId = 0);

bool loadConversationSummary(MYSQL *db,
                             long long conversationId,
                             std::string &summaryText,
                             long long &summarizedUpToId,
                             int &summarizedMsgCount);

bool createConversation(MYSQL *db,
                        std::string_view username,
                        std::string_view title,
                        long long &newId);

bool listConversations(MYSQL *db,
                       std::string_view username,
                       std::vector<std::pair<long long, std::string>> &out);

// 返回 1=本人；0=不存在(404)；-2=属于他人(403)；-1=数据库错(500)
int checkConversationOwner(MYSQL *db, long long conversationId, std::string_view username);
