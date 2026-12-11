#include "UART.h"
#include "esp_log.h"

#define BUFFER_SIZE 4100

esp_err_t USB_Serial_Init(void)
{
    /* 安装 USB-SERIAL-JTAG 驱动 */
    usb_serial_jtag_driver_config_t usb_serial_jtag_config;
    // 设置缓冲区大小为多少字节
    usb_serial_jtag_config.rx_buffer_size = BUFFER_SIZE;
    usb_serial_jtag_config.tx_buffer_size = BUFFER_SIZE;
    usb_serial_jtag_driver_install(&usb_serial_jtag_config);

    /* 检查是否连接成功 */
    if (usb_serial_jtag_is_connected() == true)
    {
        ESP_LOGI("USB_Serial_Init", "USB-SERIAL-JTAG is connected");
    }
    else
    {
        ESP_LOGD("USB_Serial_Init", "USB-SERIAL-JTAG is not connected");
        return ESP_FAIL;
    }

    return ESP_OK;
}
