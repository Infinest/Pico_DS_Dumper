#include "cart_restore.h"

#include <string.h>
#include "cart_save.h"
#ifdef NDSCART_ENABLE_ROM
#include "cart_rom.h"
#endif
#include "pico/rand.h"
#include "pico/stdlib.h"

enum { TOKEN_SIZE = 8, OFFSET_SIZE = 4 };
static uint8_t challenge[TOKEN_SIZE];
static bool challenged;
static bool armed;
static bool resolving;
static bool nand_restore;
static absolute_time_t challenge_deadline;
static absolute_time_t session_deadline;
static absolute_time_t idle_deadline;

void cart_restore_forget(void) {
    cart_save_cancel_write();
#ifdef NDSCART_ENABLE_ROM
    cart_rom_nand_cancel_write();
#endif
    challenged = armed = resolving = nand_restore = false;
    memset(challenge, 0, sizeof challenge);
}

static enum ndsc_status create_challenge(bool resolve) {
    cart_restore_forget();
    uint8_t evidence[CART_SAVE_EVIDENCE];
#ifdef NDSCART_ENABLE_ROM
    nand_restore = !resolve && cart_rom_nand_can_restore();
#endif
    if (!nand_restore) {
        enum ndsc_status status = cart_save_probe(resolve ? 4 : 0, evidence);
        if (status != NDSC_OK) return status;
        if (!(resolve ? cart_save_can_resolve() : cart_save_can_restore())) return NDSC_UNSUPPORTED_CART;
    }
    resolving = resolve;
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

static bool authorized(const uint8_t *token) {
    return armed && !time_reached(session_deadline) && !time_reached(idle_deadline) &&
           !memcmp(token, challenge, sizeof challenge);
}

static enum ndsc_status write_one(const uint8_t *payload) {
    if (resolving || !authorized(payload)) return NDSC_LOCKED;
    const uint8_t *address = payload + TOKEN_SIZE;
    uint32_t offset = (uint32_t)address[0] | ((uint32_t)address[1] << 8) |
                      ((uint32_t)address[2] << 16) | ((uint32_t)address[3] << 24);
    enum ndsc_status status;
#ifdef NDSCART_ENABLE_ROM
    if (nand_restore) status = cart_rom_nand_write_page(offset, address + OFFSET_SIZE);
    else
#endif
    status = cart_save_write_page(offset, address + OFFSET_SIZE);
    if (status == NDSC_OK) {
        idle_deadline = make_timeout_time_ms(15000);
    }
    return status;
}

bool cart_restore_handle(uint8_t opcode, uint16_t id, const uint8_t *payload, size_t size) {
    enum ndsc_status status = NDSC_INVALID;
    size_t reply_size = 0;
    uint8_t detected = 0;
    const uint8_t *reply = challenge;
    switch (opcode) {
    case NDSC_RESTORE_CHALLENGE:
        if (!size || (size == 1 && payload[0] == 4)) {
            status = create_challenge(size != 0);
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
    case NDSC_RESTORE_RESOLVE:
        if (size == TOKEN_SIZE + CART_SAVE_MIRROR_BYTES) {
            status = resolving && authorized(payload) ?
                cart_save_resolve(payload + TOKEN_SIZE, &detected) : NDSC_LOCKED;
            cart_restore_forget();
            reply = &detected;
            reply_size = status == NDSC_OK ? 1 : 0;
        }
        break;
    case NDSC_RESTORE_END:
        if (!size || (size == 1 && payload[0] == 1)) {
            if (size) cart_save_clear_resolution();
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
    ndsc_reply(opcode, id, status, reply, reply_size);
    return true;
}
