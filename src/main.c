#include <stdbool.h>
#include <stdio.h>

#include <zephyr/kernel.h>

#include <stm32g0xx_hal.h>

#include "stm32_uart_updater.h"

static int enable_dual_bank(void)
{
	FLASH_OBProgramInitTypeDef option_bytes = {0};
	HAL_StatusTypeDef status;

	if ((FLASH->OPTR & FLASH_OPTR_DUAL_BANK) != 0U) {
		return 0;
	}

	printf("Flash mode: single bank\n");
	printf("Enabling dual bank and launching option bytes...\n");

	status = HAL_FLASH_Unlock();
	if (status != HAL_OK) {
		printf("HAL_FLASH_Unlock failed: %d\n", status);
		return -1;
	}

	status = HAL_FLASH_OB_Unlock();
	if (status != HAL_OK) {
		printf("HAL_FLASH_OB_Unlock failed: %d\n", status);
		(void)HAL_FLASH_Lock();
		return -1;
	}

	option_bytes.OptionType = OPTIONBYTE_USER;
	option_bytes.USERType = OB_USER_DUAL_BANK;
	option_bytes.USERConfig = OB_USER_DUALBANK_ENABLE;

	status = HAL_FLASHEx_OBProgram(&option_bytes);
	if (status != HAL_OK) {
		printf("HAL_FLASHEx_OBProgram failed: %d\n", status);
		(void)HAL_FLASH_OB_Lock();
		(void)HAL_FLASH_Lock();
		return -1;
	}

	/*
	 * Give the polling UART console time to transmit the message.
	 * A successful option-byte launch immediately resets the MCU.
	 */
	k_msleep(100);
	(void)HAL_FLASH_OB_Launch();

	printf("HAL_FLASH_OB_Launch failed\n");
	(void)HAL_FLASH_OB_Lock();
	(void)HAL_FLASH_Lock();
	return -1;
}

static void print_current_bank(void)
{
	bool bank_swap_enabled = (FLASH->OPTR & FLASH_OPTR_nSWAP_BANK) == 0U;
	uint32_t current_bank = bank_swap_enabled ? 2U : 1U;
	uint32_t update_bank = current_bank == 1U ? 2U : 1U;

	printf("Flash mode: dual bank\n");
	printf("Current bank: Bank %u\n", current_bank);
	printf("Update target bank: Bank %u\n", update_bank);
}

int main(void)
{
	if (enable_dual_bank() != 0) {
		return 0;
	}

	print_current_bank();
	printf("Application version: %s\n", CONFIG_APP_VERSION_STRING);
	printf("Hello world\n");

	stm32_uart_updater_run();

	return 0;
}
