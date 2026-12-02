#include "wake_gate_logic.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

bool wake_gate_hours_allowed(uint16_t start_min, uint16_t end_min,
                             bool have_time, int now_min) {
    if (start_min == end_min) {
        return true;
    }
    if (!have_time || now_min < 0 || now_min >= 1440) {
        return false;
    }
    int s = (int)start_min;
    int e = (int)end_min;
    if (s < e) {
        return (now_min >= s && now_min < e);
    }
    return (now_min >= s || now_min < e);
}

void wake_gate_tokens_init(wake_gate_tokens_t *t) {
    if (t == NULL) return;
    memset(t, 0, sizeof(*t));
}

bool wake_gate_issue_token(wake_gate_tokens_t *t, uint32_t now_ms,
                           uint32_t rand_hi, uint32_t rand_lo,
                           char *out_hex, size_t out_size) {
    if (t == NULL || out_hex == NULL || out_size < WAKE_GATE_TOKEN_HEX_LEN) {
        return false;
    }
    uint64_t val = (((uint64_t)rand_hi) << 32) | (uint64_t)rand_lo;
    if (val == 0) val = 1;

    size_t idx = t->next_idx % WAKE_GATE_MAX_TOKENS;
    t->slots[idx].token = val;
    t->slots[idx].issued_ms = now_ms;
    t->slots[idx].valid = true;
    t->next_idx = (idx + 1) % WAKE_GATE_MAX_TOKENS;

    snprintf(out_hex, out_size, "%016" PRIx64, val);
    return true;
}

static bool parse_hex64(const char *hex, uint64_t *out) {
    if (hex == NULL || out == NULL) return false;
    size_t len = strlen(hex);
    if (len == 0 || len > 16) return false;
    uint64_t acc = 0;
    for (size_t i = 0; i < len; i++) {
        char c = hex[i];
        uint8_t nib = 0;
        if (c >= '0' && c <= '9') nib = (uint8_t)(c - '0');
        else if (c >= 'a' && c <= 'f') nib = (uint8_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') nib = (uint8_t)(c - 'A' + 10);
        else return false;
        acc = (acc << 4) | nib;
    }
    *out = acc;
    return true;
}

bool wake_gate_consume_token(wake_gate_tokens_t *t, uint32_t now_ms,
                             const char *hex, uint32_t ttl_ms) {
    if (t == NULL || hex == NULL) return false;
    uint64_t target = 0;
    if (!parse_hex64(hex, &target) || target == 0) return false;

    for (size_t i = 0; i < WAKE_GATE_MAX_TOKENS; i++) {
        wake_gate_token_slot_t *slot = &t->slots[i];
        if (!slot->valid) continue;
        uint32_t age = (uint32_t)(now_ms - slot->issued_ms);
        if (age > ttl_ms) {
            slot->valid = false;
            continue;
        }
        if (slot->token == target) {
            slot->valid = false;
            slot->token = 0;
            return true;
        }
    }
    return false;
}

static bool contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || *needle == 0) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool wake_gate_is_bot_ua(const char *user_agent) {
    if (user_agent == NULL || *user_agent == 0) return true;
    static const char *const k_bot_tokens[] = {
        "claudebot", "gptbot", "googlebot", "bingbot", "bytespider",
        "ahrefs", "semrush", "petalbot", "yandex", "applebot",
        "duckduckbot", "telegrambot", "slackbot", "discordbot",
        "facebookexternalhit", "whatsapp", "slurp",
        "crawler", "spider", "bot/", "bot;", "bot)",
        "curl/", "wget/", "python-", "httpx", "go-http-client",
        "libwww", "headless"
    };
    for (size_t i = 0; i < sizeof(k_bot_tokens) / sizeof(k_bot_tokens[0]); i++) {
        if (contains_ci(user_agent, k_bot_tokens[i])) {
            return true;
        }
    }
    return false;
}
