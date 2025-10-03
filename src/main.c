#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/device.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(TIMER);

#define INTERVAL CONFIG_TIMER_INTERVAL

void callback(struct k_timer *timer) {
    LOG_INF("Hello World INF");
    LOG_DBG("Hello World DBG");
    LOG_ERR("Hello World ERR");
    LOG_WRN("Hello World WRN");
}
K_TIMER_DEFINE(custom_timer, callback, NULL);

int main(void)
{
    k_timer_start(&custom_timer, K_MSEC(INTERVAL), K_MSEC(INTERVAL));
    return 0;
}