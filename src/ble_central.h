#ifndef BLE_CENTRAL_H_
#define BLE_CENTRAL_H_

#include <stdint.h>

int ble_central_init(void);
void ble_central_start_scan(void);
void ble_central_clear_bonds(void);
void ble_central_disconnect(void);
int ble_central_probe_report(void);
void ble_central_set_rumble(uint8_t big_motor, uint8_t small_motor);

#endif /* BLE_CENTRAL_H_ */
