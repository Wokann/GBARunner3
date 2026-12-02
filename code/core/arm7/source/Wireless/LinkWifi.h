#pragma once
// Minimal NDS (NTR-mode) wifi bring-up and raw 802.11 frame TX/RX for the
// GBA RFU adapter. Hardware init sequences adapted from BlocksDS
// DSWifi (MIT license, see LICENSE_DSWIFI.txt).

#ifdef __cplusplus
extern "C" {
#endif

/// @brief Powers on and initializes the wifi hardware on the given channel.
/// Only called when the wireless link is enabled in the settings.
enum LwifiInitCode {
    LWIFI_OK, LWIFI_BB_READ_BEFORE, LWIFI_BB_READ_AFTER,
    LWIFI_BB_WRITE_BEFORE, LWIFI_BB_WRITE_AFTER, LWIFI_RF_WRITE_BEFORE,
    LWIFI_RF_WRITE_AFTER, LWIFI_RX_PINS_TIMEOUT
};

enum LwifiInitCode lwifi_init(int channel, u32* rfPinsStatus, u32* powerClock);

/// Select only the DS-compatible Wi-Fi controller when booted in DSi mode.
bool lwifi_selectNtrMode(void);
void lwifi_restoreMode(void);

/// @brief Own MAC address (3 halfwords), valid after lwifi_init.
extern u16 gLinkWifiMac[3];

/// @brief Sends a raw data frame. payload must be halfword aligned.
/// Returns false when the TX slot is still busy.
bool lwifi_sendFrame(const u16* dstMac, const void* payload, u32 payloadLength, u32 seq, u32 msgType);

/// @brief Callback for received data frames (from the ARM7 polling thread).
typedef void (*lwifi_rx_func_t)(const u16* srcMac, const u8* payload, u32 payloadLength);

void lwifi_setRxCallback(lwifi_rx_func_t func);

void lwifi_poll(void);

#ifdef __cplusplus
}
#endif
