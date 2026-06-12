#include "stm32_uart_updater.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>

#include <stm32g0xx_hal.h>

#define CONSOLE_NODE DT_CHOSEN(zephyr_console)
#define FLASH_NODE DT_CHOSEN(zephyr_flash)
#define FLASH_CONTROLLER_NODE DT_CHOSEN(zephyr_flash_controller)
#define CODE_PARTITION_NODE DT_CHOSEN(zephyr_code_partition)

#define STM32_SYNC 0x7FU
#define STM32_ACK  0x79U
#define STM32_NACK 0x1FU

#define STM32_CMD_GET            0x00U
#define STM32_CMD_GET_VERSION    0x01U
#define STM32_CMD_GET_ID         0x02U
#define STM32_CMD_READ_MEMORY    0x11U
#define STM32_CMD_GO             0x21U
#define STM32_CMD_WRITE_MEMORY   0x31U
#define STM32_CMD_ERASE          0x43U
#define STM32_CMD_EXTENDED_ERASE 0x44U

#define STM32_BOOTLOADER_VERSION 0x31U
#define STM32_FLASH_BASE DT_REG_ADDR(FLASH_NODE)
#define STM32_FLASH_SIZE DT_REG_SIZE(FLASH_NODE)
#define STM32_BANK_SIZE (STM32_FLASH_SIZE / 2U)
#define APP_BANK_OFFSET DT_REG_ADDR(CODE_PARTITION_NODE)
#define UPDATE_ADDRESS (STM32_FLASH_BASE + STM32_BANK_SIZE + APP_BANK_OFFSET)
#define UPDATE_OFFSET (STM32_BANK_SIZE + APP_BANK_OFFSET)
#define UPDATE_SIZE (STM32_BANK_SIZE - APP_BANK_OFFSET)
#define LINKED_APP_ADDRESS (STM32_FLASH_BASE + APP_BANK_OFFSET)
#define LINKED_APP_SIZE UPDATE_SIZE
#define STM32_SRAM_BASE DT_REG_ADDR(DT_CHOSEN(zephyr_sram))
#define STM32_SRAM_SIZE DT_REG_SIZE(DT_CHOSEN(zephyr_sram))
#define STM32_DEVICE_DATA_BASE 0x1FFF7500U
#define STM32_DEVICE_DATA_SIZE 0x00000100U
#define STM32_OPTION_BYTES_BASE 0x1FFF7800U
#define STM32_OPTION_BYTES_SIZE 0x00000080U
#define FLASH_WRITE_GRANULARITY 8U
#define IO_TIMEOUT_MS 5000
#define RX_BUFFER_SIZE 1024U
#define EXECUTING_LOG_INTERVAL_MS 1000

static const struct device *const console = DEVICE_DT_GET(CONSOLE_NODE);
static const struct device *const flash = DEVICE_DT_GET(FLASH_CONTROLLER_NODE);
static uint8_t write_buffer[256] __aligned(FLASH_WRITE_GRANULARITY);
RING_BUF_DECLARE(rx_buffer, RX_BUFFER_SIZE);
static bool update_erased;
static bool update_written;
static uint32_t update_written_start = UINT32_MAX;
static uint32_t update_written_end;

BUILD_ASSERT(APP_BANK_OFFSET == 0U, "Application must be linked at the start of each bank");
BUILD_ASSERT(UPDATE_SIZE == STM32_BANK_SIZE, "Update partition must cover one complete bank");
BUILD_ASSERT((UPDATE_ADDRESS % FLASH_PAGE_SIZE) == 0U, "Update address must be page aligned");

static void send_byte(uint8_t value)
{
	uart_poll_out(console, value);
}

static void send_ack(void)
{
	send_byte(STM32_ACK);
}

static void send_nack(void)
{
	send_byte(STM32_NACK);
}

static void wait_console_tx_complete(void)
{
	while ((USART2->ISR & USART_ISR_TC) == 0U) {
		k_busy_wait(10);
	}
}

static uint32_t current_physical_bank(void)
{
	FLASH_OBProgramInitTypeDef option_bytes = {0};

	HAL_FLASHEx_OBGetConfig(&option_bytes);
	return (option_bytes.USERConfig & OB_USER_BANK_SWAP) != 0U ? 1U : 2U;
}

static uint32_t update_physical_bank(void)
{
	return current_physical_bank() == 1U ? 2U : 1U;
}

static void uart_rx_callback(const struct device *dev, void *user_data)
{
	uint8_t data[32];
	int received;

	ARG_UNUSED(user_data);

	if (!uart_irq_update(dev) || !uart_irq_rx_ready(dev)) {
		return;
	}

	while ((received = uart_fifo_read(dev, data, sizeof(data))) > 0) {
		(void)ring_buf_put(&rx_buffer, data, (uint32_t)received);
	}
}

static int receive_byte(uint8_t *value, int32_t timeout_ms)
{
	int64_t deadline = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < deadline) {
		if (ring_buf_get(&rx_buffer, value, 1U) == 1U) {
			return 0;
		}
		k_busy_wait(50);
	}

	return -1;
}

static int receive_block(uint8_t *data, size_t length, uint8_t *checksum)
{
	uint8_t value;

	*checksum = 0U;
	for (size_t i = 0; i < length; i++) {
		if (receive_byte(&value, IO_TIMEOUT_MS) != 0) {
			return -1;
		}
		data[i] = value;
		*checksum ^= value;
	}

	return 0;
}

static int receive_address(uint32_t *address)
{
	uint8_t bytes[4];
	uint8_t checksum;
	uint8_t received_checksum;

	if (receive_block(bytes, sizeof(bytes), &checksum) != 0 ||
	    receive_byte(&received_checksum, IO_TIMEOUT_MS) != 0 ||
	    checksum != received_checksum) {
		return -1;
	}

	*address = sys_get_be32(bytes);
	return 0;
}

static bool range_is_inside(uint32_t address, size_t length, uint32_t base, size_t size)
{
	uint64_t end = (uint64_t)address + length;

	return address >= base && end <= (uint64_t)base + size;
}

static bool range_is_readable(uint32_t address, size_t length)
{
	return range_is_inside(address, length, STM32_FLASH_BASE, STM32_FLASH_SIZE) ||
	       range_is_inside(address, length, STM32_SRAM_BASE, STM32_SRAM_SIZE) ||
	       range_is_inside(address, length, STM32_DEVICE_DATA_BASE,
			       STM32_DEVICE_DATA_SIZE) ||
	       range_is_inside(address, length, STM32_OPTION_BYTES_BASE,
			       STM32_OPTION_BYTES_SIZE);
}

static bool range_is_in_update_bank(uint32_t address, size_t length)
{
	return range_is_inside(address, length, UPDATE_ADDRESS, UPDATE_SIZE);
}

static bool range_is_in_linked_app(uint32_t address, size_t length)
{
	return range_is_inside(address, length, LINKED_APP_ADDRESS, LINKED_APP_SIZE);
}

static uint32_t map_to_update_bank(uint32_t address)
{
	if (range_is_in_linked_app(address, 1U)) {
		return UPDATE_ADDRESS + (address - LINKED_APP_ADDRESS);
	}

	return address;
}

static int erase_update_bank(void)
{
	int rc;

	if (current_physical_bank() == update_physical_bank()) {
		return -1;
	}

	if (update_erased) {
		return 0;
	}

	rc = flash_erase(flash, UPDATE_OFFSET, UPDATE_SIZE);
	if (rc == 0) {
		update_erased = true;
	}

	return rc;
}

static bool image_vector_is_valid(void)
{
	const uint32_t *vectors = (const uint32_t *)UPDATE_ADDRESS;
	uint32_t initial_sp = vectors[0];
	uint32_t reset_handler = vectors[1] & ~1U;

	return initial_sp >= DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) &&
	       initial_sp <= DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) +
			     DT_REG_SIZE(DT_CHOSEN(zephyr_sram)) &&
	       reset_handler >= LINKED_APP_ADDRESS &&
	       reset_handler < LINKED_APP_ADDRESS + LINKED_APP_SIZE;
}

static bool launch_other_bank(bool acknowledge)
{
	FLASH_OBProgramInitTypeDef option_bytes = {0};
	HAL_StatusTypeDef status;
	unsigned int irq_key;

	uart_irq_rx_disable(console);
	status = HAL_FLASH_Unlock();
	if (status == HAL_OK) {
		status = HAL_FLASH_OB_Unlock();
	}
	if (status == HAL_OK) {
		HAL_FLASHEx_OBGetConfig(&option_bytes);
		option_bytes.OptionType = OPTIONBYTE_USER;
		option_bytes.USERType = OB_USER_BANK_SWAP;
		option_bytes.USERConfig ^= OB_USER_BANK_SWAP;
		status = HAL_FLASHEx_OBProgram(&option_bytes);
	}
	if (status != HAL_OK) {
		(void)HAL_FLASH_OB_Lock();
		(void)HAL_FLASH_Lock();
		if (acknowledge) {
			send_nack();
		}
		uart_irq_rx_enable(console);
		return false;
	}

	if (acknowledge) {
		send_ack();
		wait_console_tx_complete();
	}

	/*
	 * Launch immediately after programming, matching the STM32 HAL dual-bank
	 * swap sequence. A successful launch reloads option bytes and resets.
	 */
	irq_key = irq_lock();
	(void)HAL_FLASH_OB_Launch();
	irq_unlock(irq_key);
	uart_irq_rx_enable(console);
	return false;
}

static void handle_get(void)
{
	static const uint8_t commands[] = {
		STM32_BOOTLOADER_VERSION,
		STM32_CMD_GET,
		STM32_CMD_GET_VERSION,
		STM32_CMD_GET_ID,
		STM32_CMD_READ_MEMORY,
		STM32_CMD_GO,
		STM32_CMD_WRITE_MEMORY,
		STM32_CMD_ERASE,
		STM32_CMD_EXTENDED_ERASE,
	};

	send_ack();
	send_byte(ARRAY_SIZE(commands) - 1U);
	for (size_t i = 0; i < ARRAY_SIZE(commands); i++) {
		send_byte(commands[i]);
	}
	send_ack();
}

static void handle_get_version(void)
{
	send_ack();
	send_byte(STM32_BOOTLOADER_VERSION);
	send_byte(0x00U);
	send_byte(0x00U);
	send_ack();
}

static void handle_get_id(void)
{
	uint16_t device_id = (uint16_t)HAL_GetDEVID();

	send_ack();
	send_byte(1U);
	send_byte((uint8_t)(device_id >> 8));
	send_byte((uint8_t)device_id);
	send_ack();
}

static void handle_read_memory(void)
{
	uint32_t address;
	uint32_t requested_address;
	uint8_t length_byte;
	uint8_t complement;
	size_t length;
	bool verify_completed = false;

	send_ack();
	if (receive_address(&address) != 0) {
		send_nack();
		return;
	}
	send_ack();

	if (receive_byte(&length_byte, IO_TIMEOUT_MS) != 0 ||
	    receive_byte(&complement, IO_TIMEOUT_MS) != 0 ||
	    (uint8_t)(length_byte ^ complement) != 0xFFU) {
		send_nack();
		return;
	}

	length = (size_t)length_byte + 1U;
	if (!range_is_readable(address, length)) {
		send_nack();
		return;
	}
	requested_address = address;

	/*
	 * CubeProgrammer programs a linked binary at 0x08000000. Once an update
	 * starts, serve reads from the inactive bank so its verify step checks
	 * the newly written image instead of the running image.
	 */
	if (update_erased && range_is_in_linked_app(address, length)) {
		address = map_to_update_bank(address);
		verify_completed =
			update_written &&
			update_written_start == UPDATE_ADDRESS &&
			(uint64_t)address + length >= update_written_end &&
			image_vector_is_valid();
	}

	send_ack();
	for (size_t i = 0; i < length; i++) {
		send_byte(((const uint8_t *)address)[i]);
	}

	/*
	 * CubeProgrammer may finish programming with a reset instead of GO.
	 * Once its verify read reaches the end of the written image, activate
	 * the updated bank automatically.
	 */
	if (verify_completed && range_is_in_linked_app(requested_address, length)) {
		wait_console_tx_complete();
		(void)launch_other_bank(false);
	}
}

static void handle_write_memory(void)
{
	uint32_t address;
	uint8_t length_byte;
	uint8_t checksum;
	uint8_t received_checksum;
	size_t length;
	size_t padded_length;
	uint32_t update_address;

	send_ack();
	if (receive_address(&address) != 0) {
		send_nack();
		return;
	}
	send_ack();

	if (receive_byte(&length_byte, IO_TIMEOUT_MS) != 0) {
		send_nack();
		return;
	}

	length = (size_t)length_byte + 1U;
	update_address = map_to_update_bank(address);
	checksum = length_byte;
	if (receive_block(write_buffer, length, &received_checksum) != 0) {
		send_nack();
		return;
	}
	checksum ^= received_checksum;
	if (receive_byte(&received_checksum, IO_TIMEOUT_MS) != 0 ||
	    checksum != received_checksum ||
	    !range_is_in_update_bank(update_address, length) ||
	    (update_address % FLASH_WRITE_GRANULARITY) != 0U) {
		send_nack();
		return;
	}

	padded_length = ROUND_UP(length, FLASH_WRITE_GRANULARITY);
	memset(&write_buffer[length], 0xFF, padded_length - length);

	if (erase_update_bank() != 0 ||
	    flash_write(flash, update_address - STM32_FLASH_BASE, write_buffer,
			padded_length) != 0) {
		send_nack();
		return;
	}

	update_written = true;
	update_written_start = MIN(update_written_start, update_address);
	update_written_end = MAX(update_written_end, update_address + length);
	send_ack();
}

static void handle_erase(bool extended)
{
	uint8_t value;
	uint8_t checksum = 0U;
	uint8_t expected_checksum;
	size_t remaining;
	bool mass_erase = false;

	send_ack();
	if (receive_byte(&value, IO_TIMEOUT_MS) != 0) {
		send_nack();
		return;
	}
	checksum ^= value;

	if (extended) {
		uint8_t low;

		if (receive_byte(&low, IO_TIMEOUT_MS) != 0) {
			send_nack();
			return;
		}
		checksum ^= low;
		mass_erase = value == 0xFFU && low >= 0xFCU;
		remaining = mass_erase ? 0U :
			    ((((size_t)value << 8) | low) + 1U) * 2U;
	} else {
		mass_erase = value == 0xFFU;
		remaining = mass_erase ? 0U : ((size_t)value + 1U);
	}

	for (size_t i = 0; i < remaining; i++) {
		if (receive_byte(&value, IO_TIMEOUT_MS) != 0) {
			send_nack();
			return;
		}
		checksum ^= value;
	}

	expected_checksum = (!extended && mass_erase) ? 0x00U : checksum;
	if (receive_byte(&value, IO_TIMEOUT_MS) != 0 || expected_checksum != value ||
	    erase_update_bank() != 0) {
		send_nack();
		return;
	}

	send_ack();
}

static void handle_go(void)
{
	uint32_t address;

	send_ack();
	if (receive_address(&address) != 0 ||
	    !((address >= LINKED_APP_ADDRESS &&
	       address < LINKED_APP_ADDRESS + LINKED_APP_SIZE) ||
	      address == UPDATE_ADDRESS) ||
	    !image_vector_is_valid()) {
		send_nack();
		return;
	}

	(void)launch_other_bank(true);
}

static void run_protocol(void)
{
	uint8_t command;
	uint8_t complement;

	while (true) {
		if (receive_byte(&command, IO_TIMEOUT_MS) != 0) {
			/*
			 * CubeProgrammer does not always send GO after programming.
			 * Treat an idle protocol after a valid write as update
			 * completion and activate the other bank.
			 */
			if (update_written &&
			    update_written_start == UPDATE_ADDRESS &&
			    image_vector_is_valid()) {
				(void)launch_other_bank(false);
			}
			continue;
		}
		if (command == STM32_SYNC) {
			send_ack();
			continue;
		}
		if (receive_byte(&complement, IO_TIMEOUT_MS) != 0 ||
		    (uint8_t)(command ^ complement) != 0xFFU) {
			send_nack();
			continue;
		}

		switch (command) {
		case STM32_CMD_GET:
			handle_get();
			break;
		case STM32_CMD_GET_VERSION:
			handle_get_version();
			break;
		case STM32_CMD_GET_ID:
			handle_get_id();
			break;
		case STM32_CMD_READ_MEMORY:
			handle_read_memory();
			break;
		case STM32_CMD_WRITE_MEMORY:
			handle_write_memory();
			break;
		case STM32_CMD_ERASE:
			handle_erase(false);
			break;
		case STM32_CMD_EXTENDED_ERASE:
			handle_erase(true);
			break;
		case STM32_CMD_GO:
			handle_go();
			break;
		default:
			send_nack();
			break;
		}
	}
}

void stm32_uart_updater_run(void)
{
	const struct uart_config update_uart_config = {
		.baudrate = 115200,
		.parity = UART_CFG_PARITY_EVEN,
		.stop_bits = UART_CFG_STOP_BITS_1,
		.data_bits = UART_CFG_DATA_BITS_8,
		.flow_ctrl = UART_CFG_FLOW_CTRL_NONE,
	};
	uint8_t value;
	int64_t next_executing_log = k_uptime_get();

	if (!device_is_ready(console) || !device_is_ready(flash)) {
		return;
	}

	/*
	 * Keep running with the normal 8N1 console until CubeProgrammer sends
	 * its 0x7f synchronization byte. CubeProgrammer only retries this byte
	 * once before aborting, so the first valid sync enters update mode.
	 * The even parity bit for 0x7f is high, so it is also accepted as the
	 * stop bit while in 8N1.
	 */
	while (true) {
		int64_t now = k_uptime_get();

		if (uart_poll_in(console, &value) == 0) {
			if (value == STM32_SYNC) {
				break;
			}
		}

		if (now >= next_executing_log) {
			printf("Executing...\n");
			next_executing_log = now + EXECUTING_LOG_INTERVAL_MS;
		}

		k_msleep(10);
	}

	wait_console_tx_complete();
	if (uart_configure(console, &update_uart_config) != 0) {
		return;
	}

	ring_buf_reset(&rx_buffer);
	uart_irq_rx_disable(console);
	if (uart_irq_callback_user_data_set(console, uart_rx_callback, NULL) != 0) {
		return;
	}
	uart_irq_rx_enable(console);

	/* Acknowledge the synchronization byte after switching to 8E1. */
	send_ack();
	run_protocol();
}
