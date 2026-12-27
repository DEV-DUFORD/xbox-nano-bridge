#ifndef BLE_CENTRAL_H_
#define BLE_CENTRAL_H_

#include <stdint.h>

int ble_central_init(void);
void ble_central_start_scan(void);
void ble_central_clear_bonds(void);
void ble_central_disconnect_all(void);
int ble_central_probe_port(uint8_t port);
void ble_central_set_port_rumble(uint8_t port, uint8_t big_motor, uint8_t small_motor);
void ble_central_swap_ports(uint8_t port_a, uint8_t port_b);

#endif /* BLE_CENTRAL_H_ */
