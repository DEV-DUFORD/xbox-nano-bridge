#ifndef USB_XINPUT_H_
#define USB_XINPUT_H_

#include <stdbool.h>
#include <stdint.h>

#include "nano_hid.h"

int usb_xinput_init(void);
int usb_xinput_send_report(const uint8_t report[XINPUT_REPORT_SIZE]);
bool usb_xinput_is_ready(void);

#endif /* USB_XINPUT_H_ */
