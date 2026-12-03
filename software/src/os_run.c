#include "i2c.h"
#include "aes.h"
#include "trng.h"
#include "crc.h"

#include "task_os_led.h"
#include "task_can.h"
#include "os_run.h"
#include "task_usb.h"


void os_run(void){
    crc_init();         // 初始化 CRC 模块（使能时钟）
    aes_init();         // 初始化 AES 模块
    trng_init();        // 初始化 TRNG 模块

    i2c1_init();        // 所有的硬件都要使用EEPROM, 所以必须最先初始化
    task_usb_init();
    task_os_led_init();
    task_can_init();
}
