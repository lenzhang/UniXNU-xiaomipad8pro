/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 the UniXNU-piano contributors.
 *
 * Host test of osfmk/arm64/piano_pdc.h (k27 0206), written for this tree from the header's interface and the device tree's numbers
 * (sm8750.dtsi qcom,pdc-ranges; pinctrl-sm8750.c; spmi-pmic-arb.c): pins to interrupts, the level bits, the PDC's and the TLMM's
 * configuration words, and whose a PMIC interrupt is.
 */
#include <stdio.h>
#include <string.h>

#include "piano_pdc.h"

static unsigned checks, failures;
#define CHECK(x) do { checks++; if (!(x)) { failures++; printf("test_pdc.c:%d: %s\n", __LINE__, #x); } } while (0)

static void
test_pins(void)
{
	/* first pin, first SPI, count: qcom,pdc-ranges */
	static const uint32_t r[][3] = { { 0, 745, 51 }, { 51, 527, 47 }, { 98, 609, 32 }, { 130, 717, 12 }, { 142, 251, 5 }, { 147, 796, 16 } };
	uint32_t pin = 0, off, bit;
	for (unsigned i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
		CHECK(pin == r[i][0]);
		for (uint32_t k = 0; k < r[i][2]; k++, pin++) {
			CHECK(piano_pdc_pin_to_intid(pin) == r[i][1] + k + 32);
		}
	}
	CHECK(piano_pdc_pin_to_intid(pin) == 0 && piano_pdc_pin_to_intid(UINT32_MAX) == 0);
	CHECK(piano_pdc_pin_to_intid(PIANO_PDC_SPMI_PIN) == PIANO_PDC_SPMI_INTID);
	CHECK(piano_pdc_pin_to_intid(PIANO_PDC_HALL_PIN) == PIANO_PDC_HALL_INTID);
	CHECK(piano_pdc_pin_to_intid(PIANO_PDC_KBD_PIN) == PIANO_PDC_KBD_INTID);
	CHECK(piano_pdc_pin_to_intid(PIANO_PDC_BT_PIN) == PIANO_PDC_BT_INTID);

	/* One bit per SPI from 0x164400f0, 0x64 bytes of them. */
	CHECK(piano_pdc_spi_cfg_pos(32, &off, &bit) && off == 0xf0 && bit == 1);
	CHECK(piano_pdc_spi_cfg_pos(PIANO_PDC_SPMI_INTID, &off, &bit) && off == 0xf0 + 746 / 32 * 4 && bit == 1u << 746 % 32);
	CHECK(piano_pdc_spi_cfg_pos(32 + 0x64 * 8 - 1, &off, &bit) && off == 0x150 && bit == 1u << 31);
	CHECK(!piano_pdc_spi_cfg_pos(32 + 0x64 * 8, &off, &bit) && !piano_pdc_spi_cfg_pos(31, &off, &bit));
	CHECK(!piano_pdc_spi_cfg_pos(0, &off, &bit) && !piano_pdc_spi_cfg_pos(UINT32_MAX, &off, &bit));
}

static void
test_words(void)
{
	const uint32_t gpio = PIANO_PDC_GPIO_MASK | PIANO_PDC_GPIO_STS;
	for (uint32_t cur = 0; cur < 0x100; cur++) {
		const uint32_t w = cur | 0xabc00;       /* bits that are not ours stay */
		const uint32_t line = piano_pdc_irq_cfg_arm(w, PIANO_PDC_LEVEL_HIGH, false);
		const uint32_t pin = piano_pdc_irq_cfg_arm(w, PIANO_PDC_EDGE_DUAL, true);
		CHECK((line & 0xf) == (PIANO_PDC_LEVEL_HIGH | PIANO_PDC_IRQ_ENABLE) && (line & ~0xfu) == (w & ~0xfu));
		CHECK((pin & 0xf) == (PIANO_PDC_EDGE_DUAL | PIANO_PDC_IRQ_ENABLE) && (pin & gpio) == 0);
		CHECK((pin & ~(0xfu | gpio)) == (w & ~(0xfu | gpio)));
		CHECK(piano_pdc_irq_cfg_disarm(w, false) == (w & ~PIANO_PDC_IRQ_ENABLE));
		CHECK(piano_pdc_irq_cfg_disarm(w, true) == ((w & ~PIANO_PDC_IRQ_ENABLE) | PIANO_PDC_GPIO_MASK));
		CHECK(piano_tlmm_intr_cfg_wakeup(w) == ((cur & 0x40) != 0 ? w | 0x80 : w));
	}
	CHECK((piano_pdc_irq_cfg_arm(0, 0xff, false) & ~0xfu) == 0);    /* a type is three bits */
}

#define MAP(ppid, irq) ((uint32_t)(ppid) << 8 | ((irq) ? PIANO_SPMI_IRQ_OWNER : 0))

static void
test_arbiter(void)
{
	uint32_t map[8] = { MAP(0x013, 1), MAP(0x062, 0), MAP(0x729, 1), MAP(0x729, 1), MAP(0x062, 1), 0, MAP(0x013, 0), MAP(0x100, 1) };
	uint32_t owner[8] = { 0, 0, 0, 2, 0, 0, 3, 0x18 };
	CHECK(piano_spmi_irq_ours(map, owner, 8, 0));           /* the later mapping of 0x013 takes no interrupts */
	CHECK(!piano_spmi_irq_ours(map, owner, 8, 1));          /* ours to write, not its interrupts */
	CHECK(!piano_spmi_irq_ours(map, owner, 8, 2));          /* a later mapping gives them to another EE */
	CHECK(piano_spmi_irq_ours(map, owner, 3, 2));           /* ... when the arbiter has that mapping */
	CHECK(!piano_spmi_irq_ours(map, owner, 8, 3) && piano_spmi_irq_ours(map, owner, 8, 4));
	CHECK(piano_spmi_irq_ours(map, owner, 8, 7));           /* the EE is bits 2:0 only */
	CHECK(!piano_spmi_irq_ours(map, owner, 8, 8) && !piano_spmi_irq_ours(map, owner, 8, -1));

	uint32_t words[3] = { 0, 1u << 31 | 1u << 3, 1 };
	CHECK(piano_spmi_take_apid(words, 3) == 35 && piano_spmi_take_apid(words, 3) == 63);
	CHECK(piano_spmi_take_apid(words, 2) == -1 && piano_spmi_take_apid(words, 3) == 64);
	CHECK(piano_spmi_take_apid(words, 3) == -1 && (words[0] | words[1] | words[2]) == 0);
}

int
main(void)
{
	test_pins();
	test_words();
	test_arbiter();
	printf("test_pdc: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
