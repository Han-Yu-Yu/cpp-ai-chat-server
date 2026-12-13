#include "rag_kb.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <sstream>
#include <unordered_set>

namespace
{
// 将 UTF-8 字符串切分成字符序列，同时提取中文/双字 2-gram 与英文/数字词项
std::unordered_set<std::string> extractTokens(std::string_view text)
{
    std::vector<std::string> chars;
    std::unordered_set<std::string> tokens;
    std::string asciiWord;

    auto flushAscii = [&]() {
        if (asciiWord.size() >= 2)
        {
            tokens.insert(asciiWord);
        }
        asciiWord.clear();
    };

    for (std::size_t i = 0; i < text.size();)
    {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        std::size_t len = 1;
        if ((c & 0x80) == 0)
        {
            len = 1;
        }
        else if ((c & 0xE0) == 0xC0)
        {
            len = 2;
        }
        else if ((c & 0xF0) == 0xE0)
        {
            len = 3;
        }
        else if ((c & 0xF8) == 0xF0)
        {
            len = 4;
        }
        if (i + len > text.size())
        {
            break;
        }

        if (len == 1)
        {
            if (std::isalnum(c) || c == '+' || c == '_')
            {
                const char lower = static_cast<char>(std::tolower(c));
                asciiWord.push_back(lower);
                chars.emplace_back(1, lower);
            }
            else
            {
                flushAscii();
            }
        }
        else
        {
            flushAscii();
            chars.emplace_back(text.substr(i, len));
        }
        i += len;
    }
    flushAscii();

    // 生成相邻双字 2-gram（如 "报销制度" -> "报销", "销制", "制度"）
    for (std::size_t i = 0; i + 1 < chars.size(); ++i)
    {
        tokens.insert(chars[i] + chars[i + 1]);
    }
    return tokens;
}
} // namespace

KnowledgeBase &KnowledgeBase::instance()
{
    static KnowledgeBase kb;
    return kb;
}

long long KnowledgeBase::addDoc(std::string title, std::string content)
{
    std::unique_lock<std::shared_mutex> lock(mu_);
    const long long id = nextId_++;
    docs_.push_back(KbDoc{id, std::move(title), std::move(content)});
    return id;
}

std::vector<RagHit> KnowledgeBase::search(std::string_view query, std::size_t topK) const
{
    const auto qTokens = extractTokens(query);
    if (qTokens.empty())
    {
        return {};
    }

    std::vector<RagHit> hits;
    {
        std::shared_lock<std::shared_mutex> lock(mu_);
        for (const auto &doc : docs_)
        {
            const auto dTokens = extractTokens(doc.title + " " + doc.content);
            int score = 0;
            for (const auto &t : qTokens)
            {
                if (dTokens.count(t) > 0)
                {
                    ++score;
                }
            }
            if (score > 0)
            {
                hits.push_back(RagHit{doc, score});
            }
        }
    }

    std::sort(hits.begin(), hits.end(), [](const RagHit &a, const RagHit &b) {
        if (a.score != b.score)
        {
            return a.score > b.score;
        }
        return a.doc.id < b.doc.id;
    });

    if (hits.size() > topK)
    {
        hits.resize(topK);
    }
    return hits;
}

nlohmann::json KnowledgeBase::listJson() const
{
    std::shared_lock<std::shared_mutex> lock(mu_);
    nlohmann::json arr = nlohmann::json::array();
    for (const auto &doc : docs_)
    {
        arr.push_back({{"doc_id", doc.id}, {"title", doc.title}, {"content", doc.content}});
    }
    return arr;
}

std::string buildRagPrompt(const std::vector<RagHit> &hits)
{
    std::ostringstream oss;
    oss << "以下是从内部知识库检索到的参考资料：\n";
    for (const auto &h : hits)
    {
        oss << "[doc#" << h.doc.id << " " << h.doc.title << "] " << h.doc.content << "\n";
    }
    oss << "\n回答规则：\n"
        << "1. 必须严格依据上述参考资料回答用户问题，严禁编造资料中未出现的数据或规定。\n"
        << "2. 回答末尾必须注明你引用的资料编号，例如：来源：[doc#1]。\n";
    return oss.str();
}
