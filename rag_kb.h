#pragma once

#include <cstddef>
#include <nlohmann/json.hpp>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

struct KbDoc
{
    long long id;
    std::string title;
    std::string content;
};

struct RagHit
{
    KbDoc doc;
    int score;
};

class KnowledgeBase
{
public:
    static KnowledgeBase &instance();

    long long addDoc(std::string title, std::string content);
    std::vector<RagHit> search(std::string_view query, std::size_t topK = 3) const;
    nlohmann::json listJson() const;

private:
    KnowledgeBase() = default;
    mutable std::shared_mutex mu_;
    std::vector<KbDoc> docs_;
    long long nextId_ = 1;
};

// 将命中的 Top-K 片段格式化为带来源编号 [doc#id] 的提示词
std::string buildRagPrompt(const std::vector<RagHit> &hits);
