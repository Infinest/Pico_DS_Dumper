#include "cart_restore.h"

#include <string.h>
#include "cart_save.h"
#include "pico/rand.h"
#include "pico/stdlib.h"

enum { TOKEN_SIZE = 8, OFFSET_SIZE = 4 };
static uint8_t challenge[TOKEN_SIZE];
static bool challenged;
static bool armed;
static absolute_time_t challenge_deadline;
static absolute_time_t session_deadline;
static absolute_time_t idle_deadline;

void cart_restore_forget(void) {
    challenged = armed = false;
    memset(challenge, 0, sizeof challenge);
}

static enum ndsc_status create_challenge(void) {
    cart_restore_forget();
    uint8_t evidence[CART_SAVE_EVIDENCE];
    enum ndsc_status status = cart_save_probe(0, evidence);
    if (status != NDSC_OK) {
        return status;
    }
    if (!cart_save_can_restore()) {
        return NDSC_UNSUPPORTED_CART;
    }
    uint64_t value = get_rand_64();
    for (unsigned i = 0; i < TOKEN_SIZE; ++i) {
        challenge[i] = (uint8_t)(value >> (8 * i));
    }
    challenge_deadline = make_timeout_time_ms(30000);
    challenged = true;
    return NDSC_OK;
}

static enum ndsc_status arm(const uint8_t *token) {
    if (!challenged || time_reached(challenge_deadline) ||
        memcmp(token, challenge, sizeof challenge)) {
        return NDSC_LOCKED;
    }
    challenged = false;
    armed = true;
    session_deadline = make_timeout_time_ms(600000);
    idle_deadline = make_timeout_time_ms(15000);
    return NDSC_OK;
}

static enum ndsc_status write_one(const uint8_t *payload) {
    if (!armed || time_reached(session_deadline) || time_reached(idle_deadline) ||
        memcmp(payload, challenge, sizeof challenge)) {
        return NDSC_LOCKED;
    }
    const uint8_t *address = payload + TOKEN_SIZE;
    uint32_t offset = (uint32_t)address[0] | ((uint32_t)address[1] << 8) |
                      ((uint32_t)address[2] << 16) | ((uint32_t)address[3] << 24);
    enum ndsc_status status = cart_save_write_page(offset, address + OFFSET_SIZE);
    if (status == NDSC_OK) {
        idle_deadline = make_timeout_time_ms(15000);
    }
    return status;
}

bool cart_restore_handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size) {
    enum ndsc_status status = NDSC_INVALID;
    size_t reply_size = 0;
    switch (opcode) {
    case NDSC_RESTORE_CHALLENGE:
        if (size == 0) {
            status = create_challenge();
            reply_size = status == NDSC_OK ? TOKEN_SIZE : 0;
        }
        break;
    case NDSC_RESTORE_ARM:
        if (size == TOKEN_SIZE) {
            status = arm(payload);
        }
        break;
    case NDSC_RESTORE_PAGE:
        if (size == TOKEN_SIZE + OFFSET_SIZE + CART_SAVE_PAGE_SIZE) {
            status = write_one(payload);
        }
        break;
    case NDSC_RESTORE_END:
        if (size == 0) {
            cart_restore_forget();
            status = NDSC_OK;
        }
        break;
    default:
        return false;
    }
    if (status != NDSC_OK) {
        cart_restore_forget();
    }
    ndsc_reply(opcode, id, status, challenge, reply_size);
    return true;
}
