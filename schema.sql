CREATE DATABASE IF NOT EXISTS cpp_learning
  DEFAULT CHARACTER SET utf8mb4
  DEFAULT COLLATE utf8mb4_unicode_ci;

USE cpp_learning;

CREATE TABLE IF NOT EXISTS lesson_users (
  id BIGINT PRIMARY KEY,
  name VARCHAR(64) NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS lesson_accounts (
  id BIGINT AUTO_INCREMENT PRIMARY KEY,
  username VARCHAR(64) NOT NULL UNIQUE,
  password_hash VARCHAR(255) NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS conversations (
  id BIGINT AUTO_INCREMENT PRIMARY KEY,
  username VARCHAR(64) NOT NULL,
  title VARCHAR(128) NOT NULL,
  summary_text TEXT NULL,
  summarized_up_to_id BIGINT NOT NULL DEFAULT 0,
  summarized_msg_count INT NOT NULL DEFAULT 0,
  created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
  KEY idx_conv_user_id (username, id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS chat_messages (
  id BIGINT AUTO_INCREMENT PRIMARY KEY,
  conversation_id BIGINT NOT NULL DEFAULT 0,
  message_id VARCHAR(64) NULL,
  username VARCHAR(64) NOT NULL,
  role VARCHAR(16) NOT NULL,
  content TEXT NOT NULL,
  created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
  UNIQUE KEY uk_message_id (message_id),
  KEY idx_username_id (username, id),
  KEY idx_conv_msg_id (conversation_id, id)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

-- 最小权限授权示例（请替换占位密码后以 root 执行）：
-- CREATE USER IF NOT EXISTS 'cpp_reader'@'localhost' IDENTIFIED BY '<YOUR_DB_PASSWORD>';
-- GRANT SELECT ON cpp_learning.lesson_users TO 'cpp_reader'@'localhost';
-- GRANT SELECT ON cpp_learning.lesson_accounts TO 'cpp_reader'@'localhost';
-- GRANT SELECT, INSERT ON cpp_learning.chat_messages TO 'cpp_reader'@'localhost';
-- GRANT SELECT, INSERT, UPDATE ON cpp_learning.conversations TO 'cpp_reader'@'localhost';
-- FLUSH PRIVILEGES;
