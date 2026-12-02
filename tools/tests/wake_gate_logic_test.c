#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "wake_gate_logic.h"

int main(void) {
    
    assert(wake_gate_hours_allowed(0, 0, false, -1) == true);
    assert(wake_gate_hours_allowed(480, 480, false, -1) == true);
    assert(wake_gate_hours_allowed(0, 0, true, 120) == true);

    
    assert(wake_gate_hours_allowed(420, 1350, false, 600) == false);
    assert(wake_gate_hours_allowed(420, 1350, true, -1) == false);
    assert(wake_gate_hours_allowed(420, 1350, true, 1440) == false);

    
    assert(wake_gate_hours_allowed(420, 1350, true, 419) == false);
    assert(wake_gate_hours_allowed(420, 1350, true, 420) == true);
    assert(wake_gate_hours_allowed(420, 1350, true, 900) == true);
    assert(wake_gate_hours_allowed(420, 1350, true, 1349) == true);
    assert(wake_gate_hours_allowed(420, 1350, true, 1350) == false);
    assert(wake_gate_hours_allowed(420, 1350, true, 60) == false);

    
    assert(wake_gate_hours_allowed(1320, 360, true, 1319) == false);
    assert(wake_gate_hours_allowed(1320, 360, true, 1320) == true);
    assert(wake_gate_hours_allowed(1320, 360, true, 0) == true);
    assert(wake_gate_hours_allowed(1320, 360, true, 359) == true);
    assert(wake_gate_hours_allowed(1320, 360, true, 360) == false);

    
    wake_gate_tokens_t toks;
    wake_gate_tokens_init(&toks);

    char hex[WAKE_GATE_TOKEN_HEX_LEN];
    assert(wake_gate_issue_token(&toks, 1000, 0x12345678u, 0x9abcdef0u, hex, sizeof(hex)));
    assert(strlen(hex) == 16);
    assert(strcmp(hex, "123456789abcdef0") == 0);

    
    assert(wake_gate_consume_token(&toks, 2000, "deadbeefdeadbeef", 300000) == false);
    assert(wake_gate_consume_token(&toks, 2000, "not-hex", 300000) == false);
    assert(wake_gate_consume_token(&toks, 2000, "", 300000) == false);

    
    assert(wake_gate_consume_token(&toks, 5000, hex, 300000) == true);
    assert(wake_gate_consume_token(&toks, 5001, hex, 300000) == false);

    
    assert(wake_gate_issue_token(&toks, 10000, 0x11111111u, 0x22222222u, hex, sizeof(hex)));
    assert(wake_gate_consume_token(&toks, 310001, hex, 300000) == false);

    
    char first_hex[WAKE_GATE_TOKEN_HEX_LEN];
    assert(wake_gate_issue_token(&toks, 20000, 1, 1, first_hex, sizeof(first_hex)));
    for (int i = 0; i < WAKE_GATE_MAX_TOKENS; i++) {
        char tmp[WAKE_GATE_TOKEN_HEX_LEN];
        assert(wake_gate_issue_token(&toks, (uint32_t)(20010 + i), (uint32_t)(i + 2), 99, tmp, sizeof(tmp)));
    }
    assert(wake_gate_consume_token(&toks, 21000, first_hex, 300000) == false);

    
    assert(wake_gate_is_bot_ua(NULL) == true);
    assert(wake_gate_is_bot_ua("") == true);
    assert(wake_gate_is_bot_ua("Mozilla/5.0 (compatible; ClaudeBot/1.0)") == true);
    assert(wake_gate_is_bot_ua("curl/8.5.0") == true);
    assert(wake_gate_is_bot_ua("python-requests/2.31.0") == true);
    assert(wake_gate_is_bot_ua("WhatsApp/2.23.20 A") == true);
    assert(wake_gate_is_bot_ua("Mozilla/5.0 (Linux; Android 13; CUBOT X70) AppleWebKit/537.36 Chrome/120.0.0.0 Mobile Safari/537.36") == false);
    assert(wake_gate_is_bot_ua("Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36") == false);

    printf("=== wake_gate_logic: 29 checks OK ===\n");
    return 0;
}
