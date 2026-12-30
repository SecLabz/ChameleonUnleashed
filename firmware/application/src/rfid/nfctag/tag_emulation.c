#include "tag_emulation.h"
#include "app_util_platform.h"

#include "crc_utils.h"
#include "fds_ids.h"
#include "fds_util.h"
#include "lf_tag_em.h"
#include "nfc_14a.h"
#include "nfc_mf0_ntag.h"
#include "nfc_mf1.h"
#if !defined(NFC_MF1_FAST_SIM)
#include "mf1_emulator_crypto.h"
#endif
#include "nfc_14a_4.h"
#include "nfc_desfire.h"
#include "nfc_seos.h"
#include "nfc_st25tb.h"
#if defined(PROJECT_CHAMELEON_ULTRA)
#include "nfc_15.h"
#include "picopass/picopass.h"
#include "rf_workspace.h"
#endif
#include "st25tb/model.h"
#include "rfid_main.h"
#include "rgb_marquee.h"
#include "tag_persistence.h"
#include "app_timer.h"
#include "ble_main.h"
#include "syssleep.h"

#define NRF_LOG_MODULE_NAME tag_emu
#include "nrf_log.h"
#include "nrf_log_ctrl.h"
#include "nrf_log_default_backends.h"
NRF_LOG_MODULE_REGISTER();

/*
 * A card slot can simulate up to two cards at the same time, one ID 125kHz EM410X, and one IC 13.56MHz 14A.(May be able to support more in the future)
 * When starting, you should start the startup listener on demand (there is no emulated card when there is no data, but you need to monitor the state on demand)
 * If the retrieved card slot configuration has a specified type of card, then loading the specified type of data should be carried out, and the necessary parameters of initialization should be performed.
 * When the on-field entry is detected, in addition to the relevant LED, you also need to start the emulation card according to whether the current data is loaded.
 * In the emulation card, all operations should be carried out based on the data loaded in RAM. After the analog card is over, the modified data should be preserved to Flash
 *
 * ......
 */

// Is the logo in the analog card?
bool g_is_tag_emulating = false;
static bool slot_sense_held, slot_sense_requested[3];

APP_TIMER_DEF(m_web_link_timer);
static volatile bool web_link_active, web_link_expired;
typedef struct {
    nfc_tag_14a_coll_res_entity_t res_coll;
    nfc_tag_mf0_ntag_configure_t config;
    uint8_t memory[NTAG213_TOTAL_PAGES][NFC_TAG_MF0_NTAG_DATA_SIZE];
} web_link_image_t;
static const web_link_image_t web_link_template = {
    .res_coll = {
        .size = NFC_TAG_14A_UID_DOUBLE_SIZE,
        .atqa = {0x44, 0x00},
        .uid = {0x04, 0x68, 0x95, 0xFA, 0x5C, 0x64, 0x80},
    },
    .config = {.mode_block_write = NFC_TAG_MF0_NTAG_WRITE_DENIED},
    .memory = {
        [0] = {0x04, 0x68, 0x95, 0x71},
        [1] = {0xFA, 0x5C, 0x64, 0x80},
        [2] = {0x42, 0x48, 0x00, 0x00},
        [3] = {0xE1, 0x10, 0x12, 0x0F}, // 144 NDEF bytes, read-only
        [41] = {0x04, 0x00, 0x00, 0xFF}, // no password protection
        [43] = {0xFF, 0xFF, 0xFF, 0xFF},
        [NTAG213_PAGES + 1] = {0x00, 0x04, 0x04, 0x02},
        [NTAG213_PAGES + 2] = {0x01, 0x00, 0x0F, 0x03},
    },
};

static tag_specific_type_t tag_specific_type_old2new_lf_values[][2] = {TAG_SPECIFIC_TYPE_OLD2NEW_LF_VALUES};
static tag_specific_type_t tag_specific_type_old2new_hf_values[][2] = {TAG_SPECIFIC_TYPE_OLD2NEW_HF_VALUES};
static tag_specific_type_t tag_specific_type_lf_values[] = {TAG_SPECIFIC_TYPE_LF_VALUES};
static tag_specific_type_t tag_specific_type_hf_values[] = {TAG_SPECIFIC_TYPE_HF_VALUES};

bool is_tag_specific_type_valid(tag_specific_type_t tag_type) {
#if !defined(PROJECT_CHAMELEON_ULTRA)
    if (tag_type == TAG_TYPE_ST25TB512_AT || tag_type == TAG_TYPE_SLIX_L ||
            tag_type == TAG_TYPE_SLIX || tag_type == TAG_TYPE_PICOPASS) return false;
#endif
    bool valid = false;
    for (uint16_t i = 0; i < ARRAYLEN(tag_specific_type_lf_values); i++) {
        valid |= (tag_type == tag_specific_type_lf_values[i]);
    }
    for (uint16_t i = 0; i < ARRAYLEN(tag_specific_type_hf_values); i++) {
        valid |= (tag_type == tag_specific_type_hf_values[i]);
    }
    return valid;
}
// **********************  Specific parameters start **********************

/**
 * Tag data stored in flash. Total length must be aligned by 4 bytes (whole words).
 */
static uint8_t m_tag_data_buffer_lf[20];  // LF card data buffer
static uint16_t m_tag_data_lf_crc;
static tag_data_buffer_t m_tag_data_lf = {sizeof(m_tag_data_buffer_lf), m_tag_data_buffer_lf, &m_tag_data_lf_crc};

static uint8_t m_tag_data_buffer_hf[4500];  // HF card data buffer
static uint16_t m_tag_data_hf_crc;
static tag_data_buffer_t m_tag_data_hf = {sizeof(m_tag_data_buffer_hf), m_tag_data_buffer_hf, &m_tag_data_hf_crc};

/**
 * Eight card slots, each card slot has its own unique configuration
 */
static tag_slot_config_t slotConfig ALIGN_U32 = {
    // Configure activated card slot, default activation of the 0th card slot (the first card)
    .version = TAG_SLOT_CONFIG_CURRENT_VERSION,
    .active_slot = 0,
    // Configuration card slots
    // See tag_emulation_factory_init for actual tag content
    .slots = {
        { .enabled_hf = true,  .enabled_lf = true,  .tag_hf = TAG_TYPE_MIFARE_1024, .tag_lf = TAG_TYPE_EM410X,    },  // 1
        { .enabled_hf = true,  .enabled_lf = false, .tag_hf = TAG_TYPE_MF0ICU1,     .tag_lf = TAG_TYPE_UNDEFINED, },  // 2
        { .enabled_hf = false, .enabled_lf = true,  .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_EM410X,    },  // 3
        { .enabled_hf = false, .enabled_lf = false, .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_UNDEFINED, },  // 4
        { .enabled_hf = false, .enabled_lf = false, .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_UNDEFINED, },  // 5
        { .enabled_hf = false, .enabled_lf = false, .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_UNDEFINED, },  // 6
        { .enabled_hf = false, .enabled_lf = false, .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_UNDEFINED, },  // 7
        { .enabled_hf = false, .enabled_lf = false, .tag_hf = TAG_TYPE_UNDEFINED,   .tag_lf = TAG_TYPE_UNDEFINED, },  // 8
    },
};
// The card slot configuration unique CRC, once the slot configuration changes, can be checked by CRC
static uint16_t m_slot_config_crc;

// ********************** Specific parameter ends **********************

/**
 * The data of the tag is loaded to the RAM and the mapping table of the operation of the regulating notification,
 * The mapping structure is:
 * Field -type detailed tag type Loading data The notification of the notification of the notification of the notification of the call recovery data before saving the data of the realization data of the function card data
 */
static tag_base_handler_map_t tag_base_map[] = {
    {TAG_SENSE_HF, TAG_TYPE_DESFIRE, nfc_desfire_load, nfc_desfire_save, nfc_desfire_factory, &m_tag_data_hf},
    // LF tag emulation
    {TAG_SENSE_LF, TAG_TYPE_EM410X,      lf_tag_data_loadcb,           lf_tag_em410x_data_savecb,    lf_tag_em410x_data_factory,    &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_EM410X_ELECTRA, lf_tag_data_loadcb,        lf_tag_em410x_data_savecb,    lf_tag_em410x_data_factory,    &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_HID_PROX,    lf_tag_data_loadcb,           lf_tag_hidprox_data_savecb,   lf_tag_hidprox_data_factory,   &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_IOPROX,      lf_tag_data_loadcb,           lf_tag_ioprox_data_savecb,    lf_tag_ioprox_data_factory,    &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_VIKING,      lf_tag_data_loadcb,           lf_tag_viking_data_savecb,    lf_tag_viking_data_factory,    &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_PAC,         lf_tag_data_loadcb,           lf_tag_pac_data_savecb,       lf_tag_pac_data_factory,       &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_JABLOTRON,   lf_tag_data_loadcb,           lf_tag_jablotron_data_savecb, lf_tag_jablotron_data_factory, &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_IDTECK,      lf_tag_data_loadcb,           lf_tag_idteck_data_savecb,    lf_tag_idteck_data_factory,    &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_PARADOX,     lf_tag_data_loadcb,           lf_tag_paradox_data_savecb,   lf_tag_paradox_data_factory,   &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_FARPOINTE_PYRAMID, lf_tag_data_loadcb,     lf_tag_pyramid_data_savecb,   lf_tag_pyramid_data_factory,   &m_tag_data_lf},
    {TAG_SENSE_LF, TAG_TYPE_INDALA,      lf_tag_data_loadcb,           lf_tag_indala_data_savecb,    lf_tag_indala_data_factory,    &m_tag_data_lf},
    // MF1 tag emulation
    {TAG_SENSE_HF, TAG_TYPE_MIFARE_Mini, nfc_tag_mf1_data_loadcb,      nfc_tag_mf1_data_savecb,      nfc_tag_mf1_data_factory,      &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MIFARE_1024, nfc_tag_mf1_data_loadcb,      nfc_tag_mf1_data_savecb,      nfc_tag_mf1_data_factory,      &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MIFARE_2048, nfc_tag_mf1_data_loadcb,      nfc_tag_mf1_data_savecb,      nfc_tag_mf1_data_factory,      &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MIFARE_4096, nfc_tag_mf1_data_loadcb,      nfc_tag_mf1_data_savecb,      nfc_tag_mf1_data_factory,      &m_tag_data_hf},
    // NTAG tag emulation
    {TAG_SENSE_HF, TAG_TYPE_NTAG_210,    nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_NTAG_212,    nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_NTAG_213,    nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_NTAG_215,    nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_NTAG_216,    nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    // MF0 tag emulation
    {TAG_SENSE_HF, TAG_TYPE_MF0ICU1,     nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MF0ICU2,     nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MF0UL11,     nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_MF0UL21,     nfc_tag_mf0_ntag_data_loadcb, nfc_tag_mf0_ntag_data_savecb, nfc_tag_mf0_ntag_data_factory, &m_tag_data_hf},
    // ISO14443-4 T=CL emulation
    {TAG_SENSE_HF, TAG_TYPE_HF14A_4,     nfc_tag_14a_4_data_loadcb,    nfc_tag_14a_4_data_savecb,    nfc_tag_14a_4_data_factory,    &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_SEOS,        nfc_tag_seos_data_loadcb,     nfc_tag_seos_data_savecb,     nfc_tag_seos_data_factory,     &m_tag_data_hf},
#if defined(PROJECT_CHAMELEON_ULTRA)
    {TAG_SENSE_HF, TAG_TYPE_SLIX_L, nfc_tag_15_load, nfc_tag_15_save, nfc_tag_15_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_SLIX, nfc_tag_15_load, nfc_tag_15_save, nfc_tag_15_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_PICOPASS, nfc_tag_15_load, nfc_tag_15_save, nfc_tag_15_factory, &m_tag_data_hf},
    {TAG_SENSE_HF, TAG_TYPE_ST25TB512_AT, nfc_st25tb_data_loadcb,    nfc_st25tb_data_savecb,      nfc_st25tb_data_factory,      &m_tag_data_hf},
#endif
};

static void tag_emulation_load_config(void);
static void tag_emulation_save_config(void);
static bool sync_snapshot_buffer(tag_specific_type_t type, tag_data_buffer_t *buffer);

/**
 * get the data loader for the specific type of tag
 */
static tag_datas_loadcb_t get_data_loadcb_from_tag_type(tag_specific_type_t type) {
    for (int i = 0; i < ARRAY_SIZE(tag_base_map); i++) {
        if (tag_base_map[i].tag_type == type) {
            return tag_base_map[i].data_on_load;
        }
    }
    return NULL;
}

bool tag_emulation_web_link_active(void) {
    return web_link_active;
}

static void web_link_timeout(void *context) {
    (void)context;
    web_link_expired = true;
}

static bool web_link_end(bool resume) {
    if (!web_link_active) return false;
    APP_ERROR_CHECK(app_timer_stop(m_web_link_timer));
    nfc_tag_14a_sense_switch(false);
    web_link_active = false;
    web_link_expired = false;
    g_is_tag_emulating = false;
    // Rebind the original RAM image, preserving unsaved and shadow writes.
    tag_specific_type_t type = slotConfig.slots[tag_emulation_get_slot()].tag_hf;
    tag_datas_loadcb_t loader = get_data_loadcb_from_tag_type(type);
    if (loader) loader(type, &m_tag_data_hf);
    if (resume && get_device_mode() == DEVICE_MODE_TAG) tag_emulation_sense_run();
    TAG_FIELD_LED_OFF();
    set_slot_light_color(get_color_by_slot(tag_emulation_get_slot()));
    light_up_by_slot();
    sleep_timer_start(SLEEP_DELAY_MS_BUTTON_CLICK);
    return true;
}

bool tag_emulation_web_link_stop(void) {
    return web_link_end(true);
}

void tag_emulation_web_link_start(void) {
    if (g_is_ble_connected || slot_sense_held || web_link_active) return;
    tag_mode_enter();
    tag_emulation_sense_end();
    if (!sync_snapshot_buffer(slotConfig.slots[tag_emulation_get_slot()].tag_hf, &m_tag_data_hf)) {
        tag_emulation_sense_run();
        return;
    }
#if defined(PROJECT_CHAMELEON_ULTRA)
    // Reader/sniffer operations have stopped; reuse their existing scratch RAM.
    web_link_image_t *image = rf_hf_sniff_workspace();
    STATIC_ASSERT(sizeof(*image) <= RF_HF_SNIFF_BYTES);
#else
    static web_link_image_t storage;
    web_link_image_t *image = &storage;
#endif
    memcpy(image, &web_link_template, sizeof(*image));
    static const char uri[] = "seclabz.github.io/ChameleonUnleashed/app/";
    const uint8_t header[] = {0x03, sizeof(uri) + 4, 0xD1, 0x01, sizeof(uri), 0x55, 0x04};
    uint8_t *ndef = image->memory[4];
    memcpy(ndef, header, sizeof(header));
    memcpy(ndef + sizeof(header), uri, sizeof(uri) - 1);
    ndef[sizeof(header) + sizeof(uri) - 1] = 0xFE;
    tag_data_buffer_t buffer = {sizeof(*image), (uint8_t *)image, NULL};
    nfc_tag_mf0_ntag_data_loadcb(TAG_TYPE_NTAG_213, &buffer);
    web_link_expired = false;
    web_link_active = true;
    g_is_tag_emulating = false;
    extern bool g_usb_led_marquee_enable;
    g_usb_led_marquee_enable = false;
    rgb_marquee_stop();
    set_slot_light_color(RGB_BLUE);
    uint32_t *leds = hw_get_led_array();
    for (unsigned i = 0; i < RGB_LIST_NUM; i++) nrf_gpio_pin_set(leds[i]);
    sleep_timer_stop();
    APP_ERROR_CHECK(app_timer_start(m_web_link_timer, APP_TIMER_TICKS(30000), NULL));
    nfc_tag_14a_sense_switch(true);
}

void tag_emulation_web_link_poll(void) {
    if (web_link_active && (web_link_expired || g_is_ble_connected))
        tag_emulation_web_link_stop();
}

/**
 * accordingToTheSpecifiedDetailedLabelType,ObtainTheOperationFunctionBeforeTheDataPreservationOfTheData
 */
static tag_datas_savecb_t get_data_savecb_from_tag_type(tag_specific_type_t type) {
    for (int i = 0; i < ARRAY_SIZE(tag_base_map); i++) {
        if (tag_base_map[i].tag_type == type) {
            return tag_base_map[i].data_on_save;
        }
    }
    return NULL;
}

/**
 * get factory data for specific tag type
 */
static tag_datas_factory_t get_data_factory_from_tag_type(tag_specific_type_t type) {
    for (int i = 0; i < ARRAY_SIZE(tag_base_map); i++) {
        if (tag_base_map[i].tag_type == type) {
            return tag_base_map[i].data_factory;
        }
    }
    return NULL;
}

/**
 * accordingToTheSpecifiedDetailedLabelType,ObtainItsBasicFieldInductionType
 */
tag_sense_type_t get_sense_type_from_tag_type(tag_specific_type_t type) {
    for (int i = 0; i < ARRAY_SIZE(tag_base_map); i++) {
        if (tag_base_map[i].tag_type == type) {
            return tag_base_map[i].sense_type;
        }
    }
    return TAG_SENSE_NO;
}

/**
 * Get buffer data according to tag type.
 */
tag_data_buffer_t *get_buffer_by_tag_type(tag_specific_type_t type) {
    if (type == TAG_TYPE_UNDEFINED) {
        return NULL;
    }
    for (int i = 0; i < ARRAY_SIZE(tag_base_map); i++) {
        if (tag_base_map[i].tag_type == type) {
            return tag_base_map[i].data_buffer;
        }
    }
    NRF_LOG_ERROR("no buffer valid for tag type %d.", type);
    return NULL;
}

/**
 * Load data from memory to the emulated card data.
 */
bool tag_emulation_load_by_buffer(tag_specific_type_t tag_type, bool update_crc) {
#if defined(PROJECT_CHAMELEON_ULTRA)
    if (tag_type == TAG_TYPE_SLIX_L || tag_type == TAG_TYPE_SLIX || tag_type == TAG_TYPE_PICOPASS) nfc_tag_15_prepare_load();
#endif
    // data has been read to buffer,
    // here we load buffer to the emulator to config pwm seq for the activated card slot.
    tag_datas_loadcb_t loader = get_data_loadcb_from_tag_type(tag_type);
    if (loader == NULL) {
        NRF_LOG_INFO("no data loader exists for the tag type.");
        return false;
    }

    tag_data_buffer_t *buffer = get_buffer_by_tag_type(tag_type);
    if (buffer == NULL) {
        return false;
    }

    int length = loader(tag_type, buffer);
    if (length <= 0 || length > buffer->length) return false;
    // Revisions include the live buffer. A smaller image must not retain
    // another slot's bytes beyond its native data, including in shadow mode.
    memset(buffer->buffer + length, 0, buffer->length - length);
    if (update_crc) {
        // afterReadingIsCompleted,WeCanSaveACrcOfTheCurrentDataWhenItIsStoredLater,ItCanBeUsedAsAReferenceForChangesComparison
        calc_14a_crc_lut(buffer->buffer, length, (uint8_t *)buffer->crc);
        return true;
    }
    return false;
}

/**
 * Load card data based on tag type.
 */
static bool load_data_by_tag_type(uint8_t slot, tag_specific_type_t tag_type) {
    if (tag_type == TAG_TYPE_UNDEFINED) return true;
#if defined(PROJECT_CHAMELEON_ULTRA)
    if (tag_type == TAG_TYPE_ST25TB512_AT) st25tb_unload();
    if (tag_type == TAG_TYPE_SLIX_L || tag_type == TAG_TYPE_SLIX || tag_type == TAG_TYPE_PICOPASS) nfc_tag_15_prepare_load();
#endif
    tag_data_buffer_t *buffer = get_buffer_by_tag_type(tag_type);
    tag_datas_loadcb_t loader = get_data_loadcb_from_tag_type(tag_type);
    if (!buffer || !loader) return false;
    fds_slot_record_map_t map;
    get_fds_map_by_slot_sense_type_for_dump(slot, get_sense_type_from_tag_type(tag_type), &map);
    tag_data_buffer_t image = *buffer;
    if (!fds_read_sync(map.id, map.key, &image.length, image.buffer)) return false;
    if (tag_type == TAG_TYPE_ST25TB512_AT && image.length != 80) return false;
#if defined(PROJECT_CHAMELEON_ULTRA)
    if (tag_type == TAG_TYPE_SLIX_L && image.length != NFCV_IMAGE_SIZE(NFCV_SLIX_L_BLOCKS)) return false;
    if (tag_type == TAG_TYPE_SLIX && image.length != NFCV_IMAGE_SIZE(NFCV_SLIX_BLOCKS)) return false;
    if (tag_type == TAG_TYPE_PICOPASS && image.length != PICOPASS_IMAGE_SIZE) return false;
#endif
    // The callback must see the record length, not the larger shared buffer.
    int length = loader(tag_type, &image);
    if (length <= 0 || length > image.length) return false;
    memset(image.buffer + length, 0, buffer->length - length);
    calc_14a_crc_lut(image.buffer, length, (uint8_t *)image.crc);
    return true;
}

/**
 * Save data according to the type
 */
static bool save_data_by_tag_type(uint8_t slot, tag_specific_type_t tag_type) {
    // Maybe the card slot is not enabled to use the emulation of this type of label, and skip it directly to save this data
    if (tag_type == TAG_TYPE_UNDEFINED) {
        return true;
    }

    tag_data_buffer_t *buffer = get_buffer_by_tag_type(tag_type);
    if (buffer == NULL) {
        return false;
    }

    // The length of the data to be saved by the user should not exceed the size of the global buffer
    int data_byte_length = 0;
    tag_datas_savecb_t fn_savecb = get_data_savecb_from_tag_type(tag_type);
    if (fn_savecb == NULL) {  // Make sure that there is a real estate process
        NRF_LOG_INFO("Tag data saver no impl.");
        return false;
    }

    data_byte_length = fn_savecb(tag_type, buffer);
    // Make sure to save data, we can judge whether the data has changed through CRC
    if (data_byte_length <= 0) {
        NRF_LOG_INFO("Tag type %d data no save.", tag_type);
        return true;
    }
    // Make sure that the data to be stored is not greater than the size of the current buffer area
    if (data_byte_length > buffer->length) {
        NRF_LOG_ERROR("Tag data save length overflow.", tag_type);
        return false;
    }
    uint16_t crc;
    calc_14a_crc_lut(buffer->buffer, data_byte_length, (uint8_t *)&crc);
    // Determine whether the data has changed
    if (crc == *buffer->crc) {
        NRF_LOG_INFO("Tag slot data no change, length = %d", data_byte_length);
        return true;
    }
    tag_sense_type_t sense_type = get_sense_type_from_tag_type(tag_type);
    // Get the special card slot FDS record information
    fds_slot_record_map_t map_info;
    get_fds_map_by_slot_sense_type_for_dump(slot, sense_type, &map_info);
    // Call the blocked FDS to write the function, and write the data of the specified field type of the card slot into the Flash
    bool ret = fds_write_sync(map_info.id, map_info.key, data_byte_length, buffer->buffer);
    if (ret) {
        NRF_LOG_INFO("Save tag slot data success.");
    } else {
        NRF_LOG_ERROR("Save tag slot data error.");
    }
    // After the preservation is completed, the CRC of the BUFFER in the corresponding memory
    if (ret) *buffer->crc = crc;
    return ret;
}

/**
 * Delete data according to the type
 */
static void delete_data_by_tag_type(uint8_t slot, tag_sense_type_t sense_type) {
    if (sense_type == TAG_SENSE_NO) {
        return;
    }
    fds_slot_record_map_t map_info;
    get_fds_map_by_slot_sense_type_for_dump(slot, sense_type, &map_info);
    int count = fds_delete_sync(map_info.id, map_info.key);
    NRF_LOG_INFO("Slot %d delete sense type %d data, record count: %d", slot, sense_type, count);
}

/**
 * Load the emulation card data data. Note that loading is just data operation,
 * Start the analog card, please call tag_emulation_sense_run function, otherwise you will not sensor the field event
 */
void tag_emulation_load_data(void) {
    uint8_t slot = tag_emulation_get_slot();
    load_data_by_tag_type(slot, slotConfig.slots[slot].tag_hf);
    load_data_by_tag_type(slot, slotConfig.slots[slot].tag_lf);
}

/**
 *Save the emulated card configuration data. At the right time, this function should be called for data preservation of data
 */
void tag_emulation_save_data(void) {
    tag_emulation_web_link_stop();
    uint8_t slot = tag_emulation_get_slot();
    save_data_by_tag_type(slot, slotConfig.slots[slot].tag_hf);
    save_data_by_tag_type(slot, slotConfig.slots[slot].tag_lf);
}

/**
 * @brief Get the type of labeling of the emulation card from the corresponding card slot.
 *
 * @param slot Card slot
 * @param tag_type Label
 */
void tag_emulation_get_specific_types_by_slot(uint8_t slot, tag_slot_specific_type_t *tag_types) {
    tag_types->tag_hf = slotConfig.slots[slot].tag_hf;
    tag_types->tag_lf = slotConfig.slots[slot].tag_lf;
}

/**
 * Delete the data specified by a card slot, if it is the current activated card slot data, we also need to dynamically close the emulation of this card
 */
void tag_emulation_delete_data(uint8_t slot, tag_sense_type_t sense_type) {
    // delete data
    delete_data_by_tag_type(slot, sense_type);
    // Close the corresponding card type of the corresponding card slot
    switch (sense_type) {
        case TAG_SENSE_HF: {
            slotConfig.slots[slot].tag_hf = TAG_TYPE_UNDEFINED;
            slotConfig.slots[slot].enabled_hf = false;
        }
        break;
        case TAG_SENSE_LF: {
            slotConfig.slots[slot].tag_lf = TAG_TYPE_UNDEFINED;
            slotConfig.slots[slot].enabled_lf = false;
        }
        break;
        default:
            break;
    }
    // If the deleted card slot data is currently activated (being emulated), we also need to make dynamic shutdown
    if (slotConfig.active_slot == slot) {
        tag_emulation_sense_switch(sense_type, false);
    }
}

/**
 * Set the data of a card slot to the preset data from the factory
 */
bool tag_emulation_factory_data(uint8_t slot, tag_specific_type_t tag_type) {
    tag_datas_factory_t factory = get_data_factory_from_tag_type(tag_type);
    // The process of implementing the data formatting data!
    if (factory != NULL && factory(slot, tag_type)) {
        // If the current data card slot number currently set is the current activated card slot, then we need to update to the memory
        if (tag_emulation_get_slot() == slot) {
            load_data_by_tag_type(slot, tag_type);
#if defined(PROJECT_CHAMELEON_ULTRA)
            if ((tag_type == TAG_TYPE_SLIX_L || tag_type == TAG_TYPE_SLIX || tag_type == TAG_TYPE_PICOPASS) &&
                    get_device_mode() == DEVICE_MODE_TAG)
                tag_emulation_sense_switch(TAG_SENSE_HF, true);
#endif
        }
        return true;
    }
    return false;
}

/**
 * Switch field induction monitoring status
 * @param enable: Whether to make the field induction
 */
static void tag_emulation_sense_switch_all(bool enable) {
    tag_emulation_sense_switch(TAG_SENSE_HF, enable);
    tag_emulation_sense_switch(TAG_SENSE_LF, enable);
}

/**
 * Switch field induction monitoring status
 * @param type: Field sensor type
 * @param enable: Whether to enable this type of field induction
 */
void tag_emulation_sense_switch(tag_sense_type_t type, bool enable) {
    if (type == TAG_SENSE_HF || type == TAG_SENSE_LF) slot_sense_requested[type] = enable;
    if (slot_sense_held) enable = false;
    uint8_t slot = tag_emulation_get_slot();
    // Check the parameters, not allowed to switch non -normal field
    switch (type) {
        case TAG_SENSE_NO:
            APP_ERROR_CHECK(NRF_ERROR_INVALID_PARAM);
            break;
        case TAG_SENSE_HF:
#if defined(PROJECT_CHAMELEON_ULTRA)
            if (slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX_L ||
                    slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX ||
                    slotConfig.slots[slot].tag_hf == TAG_TYPE_PICOPASS) {
                nfc_tag_14a_sense_switch(false);
                nfc_st25tb_sense_switch(false);
                nfc_tag_15_sense_switch(enable && slotConfig.slots[slot].enabled_hf);
                break;
            }
            nfc_tag_15_sense_switch(false);
            if (slotConfig.slots[slot].tag_hf == TAG_TYPE_ST25TB512_AT) {
                nfc_tag_14a_sense_switch(false);
                nfc_st25tb_sense_switch(enable && slotConfig.slots[slot].enabled_hf && st25tb_loaded());
                break;
            }
            nfc_st25tb_sense_switch(false);
#endif
            if (enable && (slotConfig.slots[slot].enabled_hf) &&
                    (slotConfig.slots[slot].tag_hf != TAG_TYPE_UNDEFINED)) {
#if !defined(NFC_MF1_FAST_SIM)
                if (slotConfig.slots[slot].tag_hf >= TAG_TYPE_MIFARE_Mini &&
                        slotConfig.slots[slot].tag_hf <= TAG_TYPE_MIFARE_4096) {
                    mf1_emulator_crypto_prepare();
                }
#endif
                nfc_tag_14a_sense_switch(true);
            } else {
                nfc_tag_14a_sense_switch(false);
            }
            break;
        case TAG_SENSE_LF:
            if (enable && (slotConfig.slots[slot].enabled_lf) &&
                    (slotConfig.slots[slot].tag_lf != TAG_TYPE_UNDEFINED)) {
                lf_tag_125khz_sense_switch(true);
            } else {
                lf_tag_125khz_sense_switch(false);
            }
            break;
    }
}

static void tag_emulation_migrate_slot_config_v0_to_v8(void) {
    // Copy old slotConfig content
    uint8_t tmpbuf[sizeof(slotConfig)];
    memcpy(tmpbuf, (uint8_t *)&slotConfig, sizeof(tmpbuf));
    NRF_LOG_INFO("Migrating slotConfig v0...");
    NRF_LOG_HEXDUMP_INFO(tmpbuf, sizeof(tmpbuf));
    // Populate new slotConfig struct
    slotConfig.version = TAG_SLOT_CONFIG_CURRENT_VERSION;
    slotConfig.active_slot = tmpbuf[0];
    for (uint8_t i = 0; i < ARRAYLEN(slotConfig.slots); i++) {
        bool enabled = tmpbuf[4 + (i * 4)] & 1;

        slotConfig.slots[i].tag_hf = tmpbuf[4 + (i * 4) + 2];
        for (uint8_t j = 0; j < ARRAYLEN(tag_specific_type_old2new_hf_values); j++) {
            if (slotConfig.slots[i].tag_hf == tag_specific_type_old2new_hf_values[j][0]) {
                slotConfig.slots[i].tag_hf = tag_specific_type_old2new_hf_values[j][1];
            }
        }
        slotConfig.slots[i].enabled_hf = slotConfig.slots[i].tag_hf != TAG_TYPE_UNDEFINED ? enabled : false;
        NRF_LOG_INFO("Slot %i HF: %02X->%04X enabled:%i", i, tmpbuf[4 + (i * 4) + 2], slotConfig.slots[i].tag_hf, slotConfig.slots[i].enabled_hf);

        slotConfig.slots[i].tag_lf = tmpbuf[4 + (i * 4) + 3];
        for (uint8_t j = 0; j < ARRAYLEN(tag_specific_type_old2new_lf_values); j++) {
            if (slotConfig.slots[i].tag_lf == tag_specific_type_old2new_lf_values[j][0]) {
                slotConfig.slots[i].tag_lf = tag_specific_type_old2new_lf_values[j][1];
            }
        }
        slotConfig.slots[i].enabled_lf = slotConfig.slots[i].tag_lf != TAG_TYPE_UNDEFINED ? enabled : false;
        NRF_LOG_INFO("Slot %i LF: %02X->%04X enabled:%i", i, tmpbuf[4 + (i * 4) + 3], slotConfig.slots[i].tag_lf, slotConfig.slots[i].enabled_lf);
    }
}

static void tag_emulation_migrate_slot_config(void) {
    switch (slotConfig.version) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6:
        case 7:
            tag_emulation_migrate_slot_config_v0_to_v8();

            /*
             * Add new migration steps ABOVE THIS COMMENT
             * `tag_emulation_save_config()` and `break` statements should only be used on the last migration step, all the previous steps must fall
             * through to the next case.
             */

            tag_emulation_save_config();
        case TAG_SLOT_CONFIG_CURRENT_VERSION:
            break;
        default:
            NRF_LOG_ERROR("Unsupported slotConfig migration attempted! (%d -> %d)", slotConfig.version, TAG_SLOT_CONFIG_CURRENT_VERSION);
            break;
    }
}

/**
 * Load the emulated card configuration data, note that loading is just a card slot configuration
 */
static void tag_emulation_load_config(void) {
    uint16_t length = sizeof(slotConfig);
    // Read the card slot configuration data
    bool ret = fds_read_sync(FDS_EMULATION_CONFIG_FILE_ID, FDS_EMULATION_CONFIG_RECORD_KEY, &length, (uint8_t *)&slotConfig);
    if (ret) {
        // After the reading is completed, we will save a BCC of the current configuration. When it is stored later, it can be used as a reference for the contrast between changes.
        calc_14a_crc_lut((uint8_t *)&slotConfig, sizeof(slotConfig), (uint8_t *)&m_slot_config_crc);
        NRF_LOG_INFO("Load tag slot config done.");
        if (slotConfig.version < TAG_SLOT_CONFIG_CURRENT_VERSION) {  // old slotConfig, need to migrate
            tag_emulation_migrate_slot_config();
        }
    } else {
        NRF_LOG_INFO("Tag slot config does not exist.");
    }
}

/**
 * Save the emulated card configuration data
 */
static void tag_emulation_save_config(void) {
    // We are configured the card slot configuration, and we need to calculate the current card slot configuration CRC code to judge whether the data below is updated
    uint16_t new_calc_crc;
    calc_14a_crc_lut((uint8_t *)&slotConfig, sizeof(slotConfig), (uint8_t *)&new_calc_crc);
    if (new_calc_crc != m_slot_config_crc) {  // Before saving, make sure that the card slot configuration has changed
        NRF_LOG_INFO("Save tag slot config start.");
        bool ret = fds_write_sync(FDS_EMULATION_CONFIG_FILE_ID, FDS_EMULATION_CONFIG_RECORD_KEY, sizeof(slotConfig), (uint8_t *)&slotConfig);
        if (ret) {
            NRF_LOG_INFO("Save tag slot config success.");
            m_slot_config_crc = new_calc_crc;
        } else {
            NRF_LOG_ERROR("Save tag slot config error.");
        }
    } else {
        NRF_LOG_INFO("Tag slot config no change.");
    }
}

/**
 * Start tag emulation
 */
void tag_emulation_sense_run(void) {
    tag_emulation_sense_switch_all(true);
}

/**
 * Stop the tag emulation. Note that this function will absolutely block NFC-related events, including awakening MCU
 * If you still need to be awakened by NFC after the MCU is required, please do not call this function
 */
void tag_emulation_sense_end(void) {
    web_link_end(false);
    TAG_FIELD_LED_OFF();
    tag_emulation_sense_switch_all(false);
}

/* Autonomous emulators without nrf_crypto. Generic Type 4 can need a live host;
 * SEOS needs crypto. Ultralight C still misses reads during fast cold startup.
 * Audit callbacks and RF behavior before extending this list. */
bool tag_emulation_rf_only_safe(void) {
    tag_slot_config_t config;
    uint16_t length = sizeof(config);
    if (!fds_read_sync(FDS_EMULATION_CONFIG_FILE_ID, FDS_EMULATION_CONFIG_RECORD_KEY,
                       &length, (uint8_t *)&config) || length != sizeof(config) ||
        config.version != TAG_SLOT_CONFIG_CURRENT_VERSION || config.active_slot >= TAG_MAX_SLOT_NUM) return false;
    uint8_t slot = config.active_slot;
    tag_specific_type_t hf = config.slots[slot].tag_hf;
    tag_specific_type_t lf = config.slots[slot].tag_lf;
    bool supported = (hf >= TAG_TYPE_MIFARE_Mini && hf <= TAG_TYPE_MIFARE_4096) ||
        (hf >= TAG_TYPE_NTAG_213 && hf <= TAG_TYPE_NTAG_212 && hf != TAG_TYPE_MF0ICU2) ||
        hf == TAG_TYPE_DESFIRE ||
        hf == TAG_TYPE_SLIX_L || hf == TAG_TYPE_SLIX || hf == TAG_TYPE_PICOPASS || hf == TAG_TYPE_ST25TB512_AT;
    return config.slots[slot].enabled_hf && supported &&
        (lf == TAG_TYPE_EM410X || lf == TAG_TYPE_UNDEFINED);
}

/** Initialize the selected tag configuration and data. */
void tag_emulation_init(void) {
    APP_ERROR_CHECK(app_timer_create(&m_web_link_timer, APP_TIMER_MODE_SINGLE_SHOT, web_link_timeout));
    tag_emulation_load_config();  // Configuration of loading the card slot of the emulation card
    tag_emulation_load_data();    // Load the data of the emulated card
}

/**
 * Save the tag data (written from RAM to Flash)
 */
void tag_emulation_save(void) {
    tag_emulation_save_config();  // Save the card slot configuration
    tag_emulation_save_data();    // Save card slot data
}

/**
 * Get the currently activated card slot index
 */
uint8_t tag_emulation_get_slot(void) {
    return slotConfig.active_slot;
}

/**
 * Set the currently activated card slot index
 */
void tag_emulation_set_slot(uint8_t index) {
    slotConfig.active_slot = index;  // Re -set to the new switched card slot
    rgb_marquee_reset();             // force animation color refresh according to new slot
}

/**
 * Switch to the card slot of the specified index, this function will automatically complete the data loading
 */
void tag_emulation_change_slot(uint8_t index, bool sense_disable) {
    if (sense_disable) {
        // Turn off the analog card to avoid triggering the emulation when switching the card slot
        tag_emulation_sense_end();
    }
    tag_emulation_save_data();      // Save the data of the current card, in case of there is a change
    g_is_tag_emulating = false;     // Reset the emulating flag
    tag_emulation_set_slot(index);  // Update the index of the activated card slot
    tag_emulation_load_data();      // Then reload the data of the card slot
    if (sense_disable) {
        // According to the configuration of the new card slot, the monitoring status of our update
        tag_emulation_sense_run();
    }
}

/**
 * Determine whether the specified card slot is enabled
 */
bool is_slot_enabled(uint8_t slot, tag_sense_type_t sense_type) {
    if (sense_type == TAG_SENSE_LF) {
        return slotConfig.slots[slot].enabled_lf;
    }
    if (sense_type == TAG_SENSE_HF) {
        return slotConfig.slots[slot].enabled_hf;
    }
    return false;
}

/**
 * Set whether the specified card slot is enabled
 */
void tag_emulation_slot_set_enable(uint8_t slot, tag_sense_type_t sense_type, bool enable) {
    // Set the capacity of the corresponding card slot directly
    if (sense_type == TAG_SENSE_LF) {
        slotConfig.slots[slot].enabled_lf = enable;
    }
    if (sense_type == TAG_SENSE_HF) {
        slotConfig.slots[slot].enabled_hf = enable;
#if defined(PROJECT_CHAMELEON_ULTRA)
        if (slot == tag_emulation_get_slot() &&
                (slotConfig.slots[slot].tag_hf == TAG_TYPE_ST25TB512_AT ||
                 slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX_L ||
                 slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX ||
                 slotConfig.slots[slot].tag_hf == TAG_TYPE_PICOPASS))
            tag_emulation_sense_switch(TAG_SENSE_HF, enable && get_device_mode() == DEVICE_MODE_TAG);
#endif
    }
}

/**
 * Find the next valid card slot
 */
uint8_t tag_emulation_slot_find_next(uint8_t slot_now) {
    uint8_t start_slot = (slot_now + 1 == TAG_MAX_SLOT_NUM) ? 0 : slot_now + 1;
    for (uint8_t i = start_slot;;) {
        if (i == slot_now) return slot_now;                                              // No other activated card slots were found after a loop
        if (slotConfig.slots[i].enabled_hf || slotConfig.slots[i].enabled_lf) return i;  // Check whether the card slot that is currently traversed is enabled, so that the capacity determines that the current card slot is the card slot that can effectively enable capacity
        i++;
        if (i == TAG_MAX_SLOT_NUM) {  // Continue the next cycle
            i = 0;
        }
    }
    return slot_now;  // If you cannot find it, the specified return value of the pass is returned by default
}

/**
 * Find the previous valid card slot
 */
uint8_t tag_emulation_slot_find_prev(uint8_t slot_now) {
    uint8_t start_slot = (slot_now == 0) ? (TAG_MAX_SLOT_NUM - 1) : slot_now - 1;
    for (uint8_t i = start_slot;;) {
        if (i == slot_now) return slot_now;                                              // No other activated card slots were found after a loop
        if (slotConfig.slots[i].enabled_hf || slotConfig.slots[i].enabled_lf) return i;  // Check whether the card slot that is currently traversed is enabled, so that the capacity determines that the current card slot is the card slot that can effectively enable capacity
        if (i == 0) {                                                                    // Continue the next cycle
            i = TAG_MAX_SLOT_NUM - 1;
        } else {
            i--;
        }
    }
    return slot_now;  // If you cannot find it, the specified return value of the pass is returned by default
}

/**
 * Set the card specified by the specified card slot card slot card type card to the specified type
 */
void tag_emulation_change_type(uint8_t slot, tag_specific_type_t tag_type) {
    tag_sense_type_t sense_type = get_sense_type_from_tag_type(tag_type);
#if defined(PROJECT_CHAMELEON_ULTRA)
    bool switching_special = slot == tag_emulation_get_slot() && sense_type == TAG_SENSE_HF &&
                             (tag_type == TAG_TYPE_ST25TB512_AT || tag_type == TAG_TYPE_SLIX_L ||
                              tag_type == TAG_TYPE_SLIX || tag_type == TAG_TYPE_PICOPASS ||
                              slotConfig.slots[slot].tag_hf == TAG_TYPE_ST25TB512_AT ||
                              slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX_L ||
                              slotConfig.slots[slot].tag_hf == TAG_TYPE_SLIX ||
                              slotConfig.slots[slot].tag_hf == TAG_TYPE_PICOPASS);
    if (switching_special)
        tag_emulation_sense_switch(TAG_SENSE_HF, false);
#endif
    NRF_LOG_INFO("sense type = %d", sense_type);
    switch (sense_type) {
        case TAG_SENSE_LF: {
            slotConfig.slots[slot].tag_lf = tag_type;
            break;
        }
        case TAG_SENSE_HF: {
            slotConfig.slots[slot].tag_hf = tag_type;
            break;
        }
        default:
            break;  // never happen
    }
    NRF_LOG_INFO("tag type = %d", tag_type);
    // After the update is completed, we need to notify the relevant data in the update of the memory
    if (sense_type != TAG_SENSE_NO &&
            (slot == tag_emulation_get_slot() ||
             (tag_type != TAG_TYPE_ST25TB512_AT && tag_type != TAG_TYPE_SLIX_L &&
              tag_type != TAG_TYPE_SLIX && tag_type != TAG_TYPE_PICOPASS &&
              slotConfig.slots[tag_emulation_get_slot()].tag_hf != TAG_TYPE_SLIX_L &&
              slotConfig.slots[tag_emulation_get_slot()].tag_hf != TAG_TYPE_SLIX &&
              slotConfig.slots[tag_emulation_get_slot()].tag_hf != TAG_TYPE_PICOPASS))) {
        load_data_by_tag_type(slot, tag_type);
        NRF_LOG_INFO("reload data success.");
    }
#if defined(PROJECT_CHAMELEON_ULTRA)
    if (switching_special && get_device_mode() == DEVICE_MODE_TAG)
        tag_emulation_sense_switch(TAG_SENSE_HF, true);
#endif
}

/**
 * The factory initialization function of the card emulation.
 * Defaults to a dual-frequency card in slot 1, a hf M1 card in slot 2, and a lf em410x card in slot 3.
 */
void tag_emulation_factory_init(void) {
    fds_slot_record_map_t map_info;

    // Initialized a dual -frequency card in the card slot, if there is no historical record, it is a new state of factory.
    if (slotConfig.slots[0].enabled_hf && slotConfig.slots[0].tag_hf == TAG_TYPE_MIFARE_1024) {
        // Initialize a high -frequency M1 card in the card slot 1, if it does not exist.
        get_fds_map_by_slot_sense_type_for_dump(0, TAG_SENSE_HF, &map_info);
        if (!fds_is_exists(map_info.id, map_info.key)) {
            tag_emulation_factory_data(0, slotConfig.slots[0].tag_hf);
        }
    }

    if (slotConfig.slots[0].enabled_lf && slotConfig.slots[0].tag_lf == TAG_TYPE_EM410X) {
        // Initialize a low -frequency EM410X card in slot 1, if it does not exist.
        get_fds_map_by_slot_sense_type_for_dump(0, TAG_SENSE_LF, &map_info);
        if (!fds_is_exists(map_info.id, map_info.key)) {
            tag_emulation_factory_data(0, slotConfig.slots[0].tag_lf);
        }
    }

    if (slotConfig.slots[1].enabled_hf && slotConfig.slots[1].tag_hf == TAG_TYPE_MF0ICU1) {
        // Initialize a high -frequency M1 card in the card slot 2, if it does not exist.
        get_fds_map_by_slot_sense_type_for_dump(1, TAG_SENSE_HF, &map_info);
        if (!fds_is_exists(map_info.id, map_info.key)) {
            tag_emulation_factory_data(1, slotConfig.slots[1].tag_hf);
        }
    }

    if (slotConfig.slots[2].enabled_lf && slotConfig.slots[2].tag_lf == TAG_TYPE_EM410X) {
        // Initialize a low -frequency EM410X card in slot 3, if it does not exist.
        get_fds_map_by_slot_sense_type_for_dump(2, TAG_SENSE_LF, &map_info);
        if (!fds_is_exists(map_info.id, map_info.key)) {
            tag_emulation_factory_data(2, slotConfig.slots[2].tag_lf);
        }
    }
}

void tag_emulation_sense_hold(bool hold) {
    slot_sense_held = hold;
    tag_emulation_sense_switch(TAG_SENSE_HF, slot_sense_requested[TAG_SENSE_HF]);
    tag_emulation_sense_switch(TAG_SENSE_LF, slot_sense_requested[TAG_SENSE_LF]);
}

static bool sync_snapshot_buffer(tag_specific_type_t type, tag_data_buffer_t *buffer) {
    if (type != TAG_TYPE_ST25TB512_AT && type != TAG_TYPE_SLIX_L && type != TAG_TYPE_SLIX && type != TAG_TYPE_PICOPASS) return true;
    tag_datas_savecb_t save = get_data_savecb_from_tag_type(type);
    if (!save) return false;
    int length = save(type, buffer);
    return length > 0 && length <= buffer->length;
}

uint32_t tag_emulation_place_revision(uint8_t slot, tag_sense_type_t sense) {
    if (slot >= TAG_MAX_SLOT_NUM || (sense != TAG_SENSE_HF && sense != TAG_SENSE_LF)) return 0;
    tag_specific_type_t type = sense == TAG_SENSE_HF ? slotConfig.slots[slot].tag_hf : slotConfig.slots[slot].tag_lf;
    uint8_t metadata[] = {type >> 8, type, is_slot_enabled(slot, sense)};
    uint32_t hash = fds_hash_bytes(2166136261u, metadata, sizeof(metadata));
    fds_slot_record_map_t map;
    get_fds_map_by_slot_sense_type_for_dump(slot, sense, &map);
    hash = fds_hash_sync(map.id, map.key, hash);
    get_fds_map_by_slot_sense_type_for_nick(slot, sense, &map);
    hash = fds_hash_sync(map.id, map.key, hash);
    tag_data_buffer_t *buffer = get_buffer_by_tag_type(type);
    if (slot == tag_emulation_get_slot() && buffer) {
        bool resume = !web_link_active &&
            (type == TAG_TYPE_ST25TB512_AT || type == TAG_TYPE_SLIX_L || type == TAG_TYPE_SLIX || type == TAG_TYPE_PICOPASS) && get_device_mode() != DEVICE_MODE_READER &&
            !slot_sense_held && slot_sense_requested[sense];
        if (resume) tag_emulation_sense_switch(sense, false);
        // The shortcut already captured the slot before borrowing RF storage.
        hash = (web_link_active || sync_snapshot_buffer(type, buffer)) ?
            fds_hash_bytes(hash, buffer->buffer, buffer->length) : 0;
        if (resume) tag_emulation_sense_switch(sense, true);
    }
    return hash;
}

static bool store_slot_config(const tag_slot_config_t *config) {
    if (!fds_write_sync(FDS_EMULATION_CONFIG_FILE_ID, FDS_EMULATION_CONFIG_RECORD_KEY,
                        sizeof(*config), (void *)config)) return false;
    slotConfig = *config;
    calc_14a_crc_lut((uint8_t *)&slotConfig, sizeof(slotConfig), (uint8_t *)&m_slot_config_crc);
    return true;
}

bool tag_emulation_snapshot(uint8_t slot, tag_sense_type_t sense,
    uint8_t *bytes, uint16_t *length, tag_specific_type_t *type) {
    if (slot >= TAG_MAX_SLOT_NUM || (sense != TAG_SENSE_HF && sense != TAG_SENSE_LF)) return false;
    *type = sense == TAG_SENSE_HF ? slotConfig.slots[slot].tag_hf : slotConfig.slots[slot].tag_lf;
    if (*type == TAG_TYPE_UNDEFINED) return false;
    if (slot != tag_emulation_get_slot()) {
        fds_slot_record_map_t map;
        get_fds_map_by_slot_sense_type_for_dump(slot, sense, &map);
        return fds_read_sync(map.id, map.key, length, bytes);
    }
    tag_data_buffer_t *buffer = get_buffer_by_tag_type(*type);
    if (!buffer || *length < buffer->length) return false;
    bool resume = get_device_mode() != DEVICE_MODE_READER && !slot_sense_held && slot_sense_requested[sense];
    bool busy;
    // Field callbacks cannot start an exchange between the busy check and pause.
    CRITICAL_REGION_ENTER();
    busy = g_is_tag_emulating;
    if (!busy && resume) {
        tag_emulation_sense_switch(sense, false);
    }
    CRITICAL_REGION_EXIT();
    if (busy) {
        return false;
    }
    bool synced = sync_snapshot_buffer(*type, buffer);
    if (synced) {
        memcpy(bytes, buffer->buffer, buffer->length);
        *length = buffer->length;
    }
    if (resume) {
        tag_emulation_sense_switch(sense, true);
    }
    return synced;
}

static bool restore_slot_buffer(tag_specific_type_t type, const uint8_t *bytes, uint16_t crc) {
    if (type == TAG_TYPE_UNDEFINED) return true;
    tag_data_buffer_t *buffer = get_buffer_by_tag_type(type);
    if (!buffer) return false;
    memcpy(buffer->buffer, bytes, buffer->length);
    bool loaded = tag_emulation_load_by_buffer(type, true);
    *buffer->crc = crc;
    return loaded;
}

bool tag_emulation_slot_configure(uint8_t slot, tag_sense_type_t sense,
    tag_specific_type_t type, bool enabled, uint8_t *scratch, size_t capacity) {
    if (!scratch || capacity < sizeof(m_tag_data_buffer_hf)) return false;
    if (slot >= TAG_MAX_SLOT_NUM || (sense != TAG_SENSE_HF && sense != TAG_SENSE_LF) ||
        (type == TAG_TYPE_UNDEFINED ? enabled : get_sense_type_from_tag_type(type) != sense)) return false;
    tag_slot_config_t config = slotConfig;
    tag_specific_type_t previous = sense == TAG_SENSE_HF ? config.slots[slot].tag_hf : config.slots[slot].tag_lf;
    if (sense == TAG_SENSE_HF) {
        config.slots[slot].tag_hf = type; config.slots[slot].enabled_hf = enabled;
    } else {
        config.slots[slot].tag_lf = type; config.slots[slot].enabled_lf = enabled;
    }
    bool active = slot == tag_emulation_get_slot();
    bool emulating = get_device_mode() != DEVICE_MODE_READER;
    if (active && emulating) tag_emulation_sense_switch(sense, false);
    tag_data_buffer_t *buffer = get_buffer_by_tag_type(previous);
    uint16_t crc = buffer ? *buffer->crc : 0;
    if (active && previous != type && buffer) memcpy(scratch, buffer->buffer, buffer->length);
    bool loaded = !active || previous == type || load_data_by_tag_type(slot, type);
    bool saved = loaded && store_slot_config(&config);
    bool ready = saved || !active || previous == type || restore_slot_buffer(previous, scratch, crc);
    if (active && emulating && ready) tag_emulation_sense_switch(sense, true);
    if (saved && active) light_up_by_slot();
    return saved;
}

bool tag_emulation_select_checked(uint8_t slot, uint8_t *scratch, size_t capacity) {
    if (!scratch || capacity < sizeof(m_tag_data_buffer_hf)) return false;
    if (slot >= TAG_MAX_SLOT_NUM) return false;
    uint8_t previous = tag_emulation_get_slot();
    bool emulating = get_device_mode() != DEVICE_MODE_READER;
    if (emulating) tag_emulation_sense_end();
    bool saved = save_data_by_tag_type(previous, slotConfig.slots[previous].tag_hf) &&
                 save_data_by_tag_type(previous, slotConfig.slots[previous].tag_lf);
    bool ready = true;
    if (saved) {
        uint8_t lf_backup[sizeof(m_tag_data_buffer_lf)];
        uint16_t previous_hf_crc = m_tag_data_hf_crc, previous_lf_crc = m_tag_data_lf_crc;
        memcpy(scratch, m_tag_data_buffer_hf, sizeof(m_tag_data_buffer_hf));
        memcpy(lf_backup, m_tag_data_buffer_lf, sizeof(lf_backup));
        g_is_tag_emulating = false;
        saved = load_data_by_tag_type(slot, slotConfig.slots[slot].tag_hf) &&
                load_data_by_tag_type(slot, slotConfig.slots[slot].tag_lf);
        if (saved) {
            tag_slot_config_t config = slotConfig;
            config.active_slot = slot;
            saved = store_slot_config(&config);
        }
        if (!saved) {
            bool hf = restore_slot_buffer(slotConfig.slots[previous].tag_hf, scratch, previous_hf_crc);
            bool lf = restore_slot_buffer(slotConfig.slots[previous].tag_lf, lf_backup, previous_lf_crc);
            ready = hf && lf;
        }
    }
    if (saved) apply_slot_change(previous, slot);
    if (emulating && ready) tag_emulation_sense_run();
    return saved;
}
