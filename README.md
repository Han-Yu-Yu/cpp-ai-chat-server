# C++17 HTTP 多会话 AI 问答服务

基于 **C++17 + Muduo + MySQL C API + RabbitMQ + libcurl** 从零构建的高并发多会话 AI 后端服务。

## 系统架构

~~~text
                       HTTP 客户端 (curl)
                               │
                 ┌─────────────▼─────────────┐
                 │  Muduo 主从 Reactor 服务   │
                 │ 1 Main Loop + 4 I/O Loops │
                 │  · HTTP 报文解析与路由分发  │
                 │  · SessionStore(shared_mutex)
                 │  · ActiveConversations(409)│
                 └──────┬─────────────┬──────┘
           快接口直接回发│             │慢聊天异步投递(队满秒回 503)
                        ▼             ▼
                   [GET /me]   [BoundedThreadPool: 4 Workers]
                                 · thread_local 独占 MySQL 连接
                                 · StrategyFactory (4 云端厂商 + Mock)
                                 · ToolRegistry (两阶段工具调用)
                                 · KnowledgeBase (UTF-8 2-gram RAG)
                                 · safeSendResponse (weak_ptr + runInLoop)
                                       │
                                       ▼ (delivery_mode=2 持久化投递)
                                 [RabbitMQ Queue]
                                       │
                        ┌──────────────┴──────────────┐
                        ▼                             ▼
               [chat_worker 进程]           [summary_worker 进程]
            手动 ACK + INSERT IGNORE        MySQL CAS 乐观锁滚动摘要
                        └──────────────┬──────────────┘
                                       ▼
                                    [MySQL]
~~~

## 核心模块

| 文件 | 职责 |
| --- | --- |
| `main.cpp` | HTTP 解析、路由、SessionStore（读写锁）、thread_local MySQL、同会话 409 守卫、`safeSendResponse` |
| `thread_pool.h` | 手写有界业务线程池（`mutex` + `condition_variable` + 队满 503 背压 + 优雅退出） |
| `ai_strategy.h/cpp` | `AIStrategy` 多态基类 + 单例注册式工厂 `StrategyFactory`（DeepSeek/智谱/通义千问/硅基流动/Mock） |
| `tool_registry.h/cpp` | `ToolRegistry` 单例工具表（`localtime_r` 查时间、`calculate` 四则运算）与两阶段调用闭环 |
| `rag_kb.h/cpp` | `KnowledgeBase`（`shared_mutex` + UTF-8 2-gram 检索 + `[doc#id]` 引用注入 + 0 命中短路防幻觉） |
| `db.h/db.cpp` | MySQL C API 预处理语句查询、多会话归属校验与摘要水位线读取 |
| `mq.h/mq.cpp` | RabbitMQ 持久化消息投递与 32 位十六进制 `message_id` 生成 |
| `chat_worker.cpp` | 独立消费进程：手动 ACK + 唯一索引 `INSERT IGNORE` 幂等落库 |
| `summary_worker.cpp` | 独立后台摘要进程：水位线 CAS 乐观锁滚动压缩长对话历史 |

## 核心接口

- **鉴权与用户**：`POST /login`、`GET /me`、`POST /logout`、`GET /users/{id}`
- **多会话问答**：`POST /conversations`、`GET /conversations`、`POST /conversations/{id}/chat`
  - 可选请求头：`X-Model: deepseek|zhipu|qwen|siliconflow|mock`、`X-Enable-Tools: 1`、`X-Enable-Rag: 1`
- **元信息与知识库**：`GET /models`、`GET /tools`、`POST /kb`（`title|content`）、`GET /kb`

## 依赖与构建运行（Ubuntu / WSL）

~~~bash
# 1. 初始化数据库表与最小权限（参考 schema.sql）
# 2. 设置环境变量（建议放入 chmod 600 的本地 env 文件，勿提交到 Git）
export CPP_DB_PASSWORD="<db_password>"
export DEEPSEEK_API_KEY="<deepseek_key>"
export ZHIPU_API_KEY="<zhipu_key>"
export DASHSCOPE_API_KEY="<qwen_key>"
export SILICONFLOW_API_KEY="<siliconflow_key>"

# 3. 编译全部 3 个可执行目标
cmake -S . -B build
cmake --build build

# 4. 启动服务（分别在不同终端运行）
./build/server
./build/chat_worker
./build/summary_worker

# 5. 运行零费用端到端回归测试
chmod +x smoke_test.sh
./smoke_test.sh
~~~

## 已验证关键指标

- **慢调用隔离压测**：4 个慢聊天并发期间，`GET /me` 耗时由改造前 `1.85s–3.29s` 降至 `0.36ms–0.86ms`（下降 `99.97%`）。
- **有界队列背压**：`CHAT_POOL_MAX_QUEUE=1`（4 Worker + 队列上限 1）下 7 并发慢聊天精准实现 5 个 `200` + 2 个约 `1.1ms` 秒回 `503`。
- **并发线程安全**：TSan（`-fsanitize=thread`）2 写 4 读对照中，加锁版 `SessionStore` 0 data races；4 I/O 线程 20 并发混合请求 20/20 返回 `200`。
- **长对话滚动摘要 A/B**：24 条消息对照中，前台输入由 `285` 降至 `227` tokens（`-20.4%`）并准确召回早期设定，40 条显式更正后成功覆盖旧值；攒批 28 条单次压缩较 4 次小批压缩省约 `60%` 压缩成本。
