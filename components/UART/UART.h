#ifndef UART_H
#define UART_H

#include "driver/uart.h"
#include "driver/usb_serial_jtag.h"

esp_err_t USB_Serial_Init(void);
esp_err_t USB_Serial_SendString(const char *str);

#endif // UART_H