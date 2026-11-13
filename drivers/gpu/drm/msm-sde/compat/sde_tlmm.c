// SPDX-License-Identifier: GPL-2.0-only
/*
 * SDE compat: msm_gpio_get_pin_address() for SM8150, which the upstream
 * pinctrl driver does not export. The TE check needs a pin's TLMM config
 * register to give the pin back to mdp_vsync after requesting its IRQ.
 */
#include <linux/device.h>
#include <linux/gpio.h>
#include <linux/gpio/driver.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/pinctrl/qcom-pinctrl.h>

/* tile of each GPIO, from the PINGROUP() table in pinctrl-sm8150.c */
static const char sm8150_gpio_tiles[] =
	"SSSSSSSSNNNNNNNNNNNNNEEEEEEEEEENNNNNNNSNNNNEEEEEEE"
	"ESSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSSNNNNENNNNNNNNNNSS"
	"SSNNNWWWWWWWWWSSSSSSSSSSSWSSSSSSSSSSSSSSSSSSSSSSSS"
	"SSSSSWWWWWWWWWWWWWWNNNNNN";

bool msm_gpio_get_pin_address(unsigned int gpio, struct resource *res)
{
	static const char * const names[] = {
		['N'] = "north", ['S'] = "south", ['E'] = "east", ['W'] = "west",
	};
	struct gpio_desc *desc = gpio_to_desc(gpio);
	struct gpio_device *gdev;
	struct gpio_chip *gc;
	struct device_node *np;
	struct resource tile;
	unsigned int pin;
	int idx;

	if (!desc)
		return false;

	/* legacy numbers are global: the TLMM register goes by the chip's own pin */
	gdev = gpiod_to_gpio_device(desc);
	gc = gpio_device_get_chip(gdev);
	pin = gpio - gpio_device_get_base(gdev);
	np = gc && gc->parent ? gc->parent->of_node : NULL;
	if (!np || !of_device_is_compatible(np, "qcom,sm8150-pinctrl") ||
	    pin >= sizeof(sm8150_gpio_tiles) - 1)
		return false;

	idx = of_property_match_string(np, "reg-names",
				       names[(int)sm8150_gpio_tiles[pin]]);
	if (idx < 0 || of_address_to_resource(np, idx, &tile))
		return false;

	/* each GPIO has a 4 KiB block, config register first */
	res->start = tile.start + 0x1000 * pin;
	res->end = res->start + 0x1000 - 1;
	res->flags = IORESOURCE_MEM;
	return res->end <= tile.end;
}
