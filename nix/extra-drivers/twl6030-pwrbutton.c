// SPDX-License-Identifier: GPL-2.0-only
/*
 * TWL6030 PWRON button as KEY_POWER. Mainline's twl4030-pwrbutton only
 * handles the TWL4030; this is the stock Glass (3.4) twl6030-pwrbutton
 * driver on the mainline TWL6030 interrupt domain (hwirq 0 = PWRON).
 */
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/mfd/twl.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>

#define STS_HW_CONDITIONS	0x21
#define STS_PWRON		BIT(0)	/* 0 while the button is held */
#define PWRON_INT		BIT(0)

static irqreturn_t twl6030_pwrbutton_irq(int irq, void *data)
{
	struct input_dev *input = data;
	u8 sts;

	if (twl_i2c_read_u8(TWL6030_MODULE_ID0, &sts, STS_HW_CONDITIONS)) {
		dev_err(input->dev.parent, "cannot read button state\n");
		return IRQ_HANDLED;
	}
	input_report_key(input, KEY_POWER, !(sts & STS_PWRON));
	input_sync(input);
	return IRQ_HANDLED;
}

static int twl6030_pwrbutton_probe(struct platform_device *pdev)
{
	struct input_dev *input;
	int irq, err;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	input = devm_input_allocate_device(&pdev->dev);
	if (!input)
		return -ENOMEM;
	input->name = "twl6030_pwrbutton";
	input->phys = "twl6030_pwrbutton/input0";
	input_set_capability(input, EV_KEY, KEY_POWER);

	err = devm_request_threaded_irq(&pdev->dev, irq, NULL, twl6030_pwrbutton_irq,
					IRQF_ONESHOT, "twl6030_pwrbutton", input);
	if (err)
		return dev_err_probe(&pdev->dev, err, "cannot request irq %d\n", irq);

	err = input_register_device(input);
	if (err)
		return err;

	twl6030_interrupt_unmask(PWRON_INT, REG_INT_MSK_LINE_A);
	twl6030_interrupt_unmask(PWRON_INT, REG_INT_MSK_STS_A);

	/* A press wakes the Glass from suspend. */
	err = devm_device_init_wakeup(&pdev->dev);
	return err ?: devm_pm_set_wake_irq(&pdev->dev, irq);
}

static const struct of_device_id twl6030_pwrbutton_of_match[] = {
	{ .compatible = "ti,twl6030-pwrbutton" },
	{ }
};
MODULE_DEVICE_TABLE(of, twl6030_pwrbutton_of_match);

static struct platform_driver twl6030_pwrbutton_driver = {
	.probe = twl6030_pwrbutton_probe,
	.driver = {
		.name = "twl6030-pwrbutton",
		.of_match_table = twl6030_pwrbutton_of_match,
	},
};
module_platform_driver(twl6030_pwrbutton_driver);

MODULE_DESCRIPTION("TWL6030 power button");
MODULE_LICENSE("GPL");
