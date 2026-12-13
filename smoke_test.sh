#!/usr/bin/env bash
set -euo pipefail
BASE="${BASE_URL:-http://127.0.0.1:9000}"
ALICE_PW="${ALICE_PASSWORD:?请先设置环境变量 ALICE_PASSWORD}"
COOKIE_FILE=$(mktemp)
trap 'rm -f "$COOKIE_FILE"' EXIT

check_eq() {
  [[ "$3" == "$2" ]] || { echo "[FAIL] $1: expected=$2 actual=$3"; exit 1; }
  echo "[PASS] $1 ($3)"
}
check_has() {
  [[ "$3" == *"$2"* ]] || { echo "[FAIL] $1: missing '$2' in '$3'"; exit 1; }
  echo "[PASS] $1"
}

check_eq "GET /chat" "200" "$(curl -s -o /dev/null -w "%{http_code}" "$BASE/chat")"
check_eq "未登录 GET /me" "401" "$(curl -s -o /dev/null -w "%{http_code}" "$BASE/me")"
check_eq "POST /login" "200" "$(curl -s -c "$COOKIE_FILE" -o /dev/null -w "%{http_code}" -d "username=alice&password=$ALICE_PW" "$BASE/login")"
check_eq "GET /me" "alice" "$(curl -s -b "$COOKIE_FILE" "$BASE/me")"
check_has "GET /models" "siliconflow" "$(curl -s "$BASE/models")"
check_has "GET /tools" "calculate" "$(curl -s "$BASE/tools")"

cid=$(curl -s -b "$COOKIE_FILE" --data-binary 'smoke' "$BASE/conversations" | python3 -c "import sys,json; print(json.load(sys.stdin)['conversation_id'])")
echo "[PASS] POST /conversations (id=$cid)"
check_has "X-Model: mock" "[mock] echo: hi" "$(curl -s -b "$COOKIE_FILE" -H "X-Model: mock" --data-binary 'hi' "$BASE/conversations/$cid/chat")"
check_eq "未知模型 400" "400" "$(curl -s -o /dev/null -w "%{http_code}" -b "$COOKIE_FILE" -H "X-Model: gpt-999" --data-binary 'hi' "$BASE/conversations/$cid/chat")"
check_has "POST /kb" "doc_id" "$(curl -s -b "$COOKIE_FILE" --data-binary '测试规范|所有接口需回归' "$BASE/kb")"
check_has "RAG 0命中拒答" "拒绝回答" "$(curl -s -b "$COOKIE_FILE" -H "X-Model: mock" -H "X-Enable-Rag: 1" --data-binary '木星门禁密码？' "$BASE/conversations/$cid/chat")"
check_eq "POST /logout" "200" "$(curl -s -b "$COOKIE_FILE" -o /dev/null -w "%{http_code}" -X POST "$BASE/logout")"
check_eq "登出后 401" "401" "$(curl -s -b "$COOKIE_FILE" -o /dev/null -w "%{http_code}" "$BASE/me")"
echo "=== ALL SMOKE TESTS PASSED (13/13) ==="
