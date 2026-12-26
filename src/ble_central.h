#ifndef BLE_CENTRAL_H_
#define BLE_CENTRAL_H_

int ble_central_init(void);
void ble_central_start_scan(void);
void ble_central_clear_bonds(void);
void ble_central_disconnect(void);

#endif /* BLE_CENTRAL_H_ */
