#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>









#define WAKE_GATE_MAX_TOKENS 32
#define WAKE_GATE_TOKEN_HEX_LEN 17 

typedef struct {
    uint64_t token;
    uint32_t issued_ms;
    bool     valid;
} wake_gate_token_slot_t;

typedef struct {
    wake_gate_token_slot_t slots[WAKE_GATE_MAX_TOKENS];
    size_t                 next_idx;
} wake_gate_tokens_t;





bool wake_gate_hours_allowed(uint16_t start_min, uint16_t end_min,
                             bool have_time, int now_min);

void wake_gate_tokens_init(wake_gate_tokens_t *t);



bool wake_gate_issue_token(wake_gate_tokens_t *t, uint32_t now_ms,
                           uint32_t rand_hi, uint32_t rand_lo,
                           char *out_hex, size_t out_size);


bool wake_gate_consume_token(wake_gate_tokens_t *t, uint32_t now_ms,
                             const char *hex, uint32_t ttl_ms);



bool wake_gate_is_bot_ua(const char *user_agent);
