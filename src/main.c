#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/printk.h>

#define LED0_NODE DT_NODELABEL(led0)
#define BUTTON0_NODE DT_NODELABEL(sw0)

static const struct gpio_dt_spec led = GPIO_DT_SPEC_GET_OR(LED0_NODE, gpios, {0});
static const struct gpio_dt_spec button = GPIO_DT_SPEC_GET_OR(BUTTON0_NODE, gpios, {0});

int main()
{
    const struct device *gpio0_dev;
    int ret;

    gpio0_dev = DEVICE_DT_GET(DT_NODELABEL(gpio0));
    if (!device_is_ready(gpio0_dev)) {
        printk("Erro: GPIO0 não está pronto\n");
        return;
    }

    ret = gpio_pin_configure(gpio0_dev, 0, GPIO_OUTPUT_INACTIVE);
    if (ret < 0) {
        printk("Falha ao configurar LED\n");
        return;
    }

    ret = gpio_pin_configure(gpio0_dev, 1, GPIO_INPUT);
    if (ret < 0) {
        printk("Falha ao configurar botão\n");
        return;
    }

    printk("Loop principal iniciado\n");

    while (1) {
        int val = gpio_pin_get(gpio0_dev, 1);
        if (val > 0) {
            gpio_pin_set(gpio0_dev, 0, 1);
            printk("Botão pressionado - LED ON\n");
        } else {
            gpio_pin_set(gpio0_dev, 0, 0);
            printk("Botão solto - LED OFF\n");
        }

        k_sleep(K_MSEC(500));
    }

    return 0;
}
