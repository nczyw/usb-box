#ifndef TASK_USB_H
#define TASK_USB_H

#include "rtthread.h"

#define USB_RX_STACK_SIZE    2024
#define USB_RX_PRIORITY      30
#define USB_RX_TIMESLICE     10

void task_usb_init(void);

#endif