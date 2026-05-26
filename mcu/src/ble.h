/*
 * ble.h -- Nordic UART Service (NUS) BLE peripheral.
 *
 * Brings up the BLE stack and advertises as a connectable Nordic UART
 * Service peripheral (6E400001-B5A3-F393-E0A9-E50E24DCCA9E). Incoming NUS
 * RX bytes are parsed as display-control commands. The RX callback only
 * queues work; VFD writes run on the system workqueue because vfd_putc /
 * vfd_bar_set are not callback-safe against the scan thread.
 *
 * Text protocol, newline-delimited:
 *   SHOW <page>
 *   CLR <page>
 *   TEXT <page> <grid> <text...>  (display bytes are single-byte extended
 *                                  ASCII; text-mode payload accepts bytes
 *                                  0x20..0xFF)
 *   BAR <page> <grid> <mask>
 *   MON ON [page]
 *   MON OFF
 *   MON SHOW
 *   TIME HH:MM[:SS]
 *   DATE YYYY-MM-DD
 *   STAT <cpu> <mem> <gpu> <rx_bps> <tx_bps>
 *   NOTIFY <text...>
 *   NOTIFY CLR
 *
 * Binary protocol:
 *   A5 LEN OP PAYLOAD... XOR
 * where LEN counts OP + PAYLOAD, XOR covers LEN through payload, and the
 * supported OP values are 0x01 SHOW, 0x02 CLR, 0x03 TEXT, 0x04 BAR,
 * 0x10 MON_CTRL, 0x11 MON_TIME, 0x12 MON_STATS, 0x13 MON_DATE,
 * 0x20 NOTIFY, and 0x21 NOTIFY_CLEAR. Binary TEXT and NOTIFY can carry
 * all display bytes, including 0x01..0x1F symbol glyphs.
 *
 * Responses are error-only: successful commands are silent; failures are
 * reported as "ERR <code> <reason>\n" over NUS TX when a central is
 * connected.
 *
 * Public API:
 *   - ble_init():  bt_enable + bt_nus_init.
 *   - ble_start(): start connectable advertising.
 *   - ble_send():  thin wrapper for bt_nus_send() on the current connection.
 */

#ifndef BLE_H
#define BLE_H

#include <stdint.h>

int  ble_init(void);
void ble_start(void);

/* Send up to (NUS MTU - 3) bytes to the currently connected central via the
 * NUS TX characteristic. Returns -ENOTCONN if no central is connected,
 * otherwise the bt_nus_send() return value. */
int  ble_send(const uint8_t *data, uint16_t len);

#endif /* BLE_H */
