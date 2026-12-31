/* The air: transport between a Wii U console's DRH and the GamePad's Wi-Fi chip.
 * Supports:
 *   - in-process loopback (unit tests),
 *   - UDP AP mode (air_listen_udp),
 *   - UDP Station client mode (air_connect_udp: connects this standalone GamePad to a remote access point).
 * Note: For talking to a REAL Wii U over 5 GHz Wi-Fi, gamepad::Station uses host::radio::UsbStaBridge directly. */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
enum { AIR_ACCESS_POINT = 0, AIR_STATION = 1 };
void air_put(int to, const uint8_t *msg, int len);
int  air_get(int at, uint8_t *buf, int max);
int  air_wait(int at, int ms);
int  air_listen_udp(const char *address, int port);
int  air_connect_udp(const char *address, int port);
void air_disconnect_udp(void);
int  air_external(void);
int  air_udp_client(void);
void air_clear(int at);
unsigned air_depth(int at);
uint64_t air_latest_time(void);
#ifdef __cplusplus
}
#endif
