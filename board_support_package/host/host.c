/**
 ******************************************************************************
 * @file    host.c
 * @brief   Implementation of MSB <-> BC Serial Communication Protocol Driver
 *          over USART2 utilizing thread-safe DMA TX/RX, FSM parser,
 *          and central statistics engine.
 *          All comments in ASCII English.
 ******************************************************************************
 */

#include "host.h"
#include <string.h>

/* ========================================================================= */
/*  PRIVATE TYPE DEFINITIONS & VARIABLES                                     */
/* ========================================================================= */

/* FSM States for byte-by-byte incoming packet reconstruction */
typedef enum {
    RX_STATE_FIND_START = 0,
    RX_STATE_COLLECT_DATA,
    RX_STATE_GET_CRC_L,
    RX_STATE_GET_CRC_H,
    RX_STATE_VERIFY_XOR
} Rx_ParserState_t;

/* Driver context structure containing synchronization primitives */
typedef struct {
    UART_HandleTypeDef *huart;
    osMutexId_t         tx_mutex;   /* Protects tx_buf from concurrent task access */
    osSemaphoreId_t     tx_sem;     /* Blocks transmitting task until DMA TX finishes */
    osSemaphoreId_t     rx_sem;     /* Wakes the consumer task when bytes enter the ring */
} host_uart_context_t;

static host_uart_context_t host_ctx = {0};

/* Global statistics and connection trackers */
Host_Stats_t       host_stats           = {0};
volatile uint32_t  last_bc_packet_tick  = 0;
volatile bool      is_bc_link_error     = true;

/* Static DMA buffers */
static uint8_t host_rx_buf[HOST_RX_BUF_SIZE];
static uint8_t host_tx_buf[HOST_TX_BUF_SIZE];

/* Lock-free SPSC byte ring: UART ISR producer -> task consumer.
   Sized 1024 B = 32 packets: survives ~80 ms of consumer stall at
   400 Hz inbound traffic. Parsing and FPGA access must never run
   in ISR context (FreeRTOS restriction) - they happen in the task
   via host_process_rx_pending(). */
#define HOST_RX_RING_SIZE  1024U
static uint8_t             host_rx_ring[HOST_RX_RING_SIZE];
static volatile uint32_t   host_rx_wr = 0U;   /* moved by ISR only */
static volatile uint32_t   host_rx_rd = 0U;   /* moved by task only */

/* Consumer cursor into the CIRCULAR DMA buffer (HAL_UARTEx_ReceiveToIdle_DMA).
   DMA RX never stops: HAL fires RxEventCallback at Half, Full and Idle with
   the absolute write position; we drain [old_pos..new_pos) with wrap.
   No re-arm from ISR => no __HAL_LOCK race with tasks and no dead windows. */
static volatile uint16_t   host_dma_old_pos = 0U;

/* ========================================================================= */
/*  PRIVATE PROTOCOL HELPER FUNCTIONS                                        */
/* ========================================================================= */

//-----------------------------------------------------------------------------
// Computes CRC-16-CCITT (Poly: 0x1021, Init: 0xFFFF) over byte buffer
//-----------------------------------------------------------------------------
static uint16_t	compute_crc16(const uint8_t *data, uint16_t length){
	uint16_t crc = MSB_CRC_INIT;

	for(uint16_t i = 0; i < length; i++){
		crc ^= ((uint16_t)data[i] << 8);
		for(uint8_t bit = 0; bit < 8; bit++){
			if(crc & 0x8000U){
				crc = (crc << 1) ^ MSB_CRC_POLYNOMIAL;
			} else {
				crc = crc << 1;
			}
		}
	}
	return crc;
}

//-----------------------------------------------------------------------------
// Computes cumulative XOR checksum over byte buffer
//-----------------------------------------------------------------------------
static uint8_t	compute_xor(const uint8_t *data, uint16_t length){
	uint8_t xor_val = 0U;

	for(uint16_t i = 0; i < length; i++){
		xor_val ^= data[i];
	}
	return xor_val;
}

//-----------------------------------------------------------------------------
// Byte-by-byte incoming packet FSM parser (BC -> MSB)
//-----------------------------------------------------------------------------
static void	host_process_rx_byte(uint8_t rx_byte){
	static Rx_ParserState_t state = RX_STATE_FIND_START;
	static uint16_t         data_idx = 0U;
	static uint8_t          packet_parsing_buf[MSB_PACKET_SIZE];

	switch(state){
		case RX_STATE_FIND_START:
			if(rx_byte == MSB_START_BYTE_BC){ // Match 0x55
				packet_parsing_buf[0] = rx_byte;
				data_idx = 0U;
				state = RX_STATE_COLLECT_DATA;
			}
			break;

		case RX_STATE_COLLECT_DATA:
			packet_parsing_buf[1 + data_idx] = rx_byte;
			data_idx++;
			if(data_idx >= MSB_DATA_SIZE){
				state = RX_STATE_GET_CRC_L;
			}
			break;

		case RX_STATE_GET_CRC_L:
			packet_parsing_buf[29] = rx_byte;
			state = RX_STATE_GET_CRC_H;
			break;

		case RX_STATE_GET_CRC_H:
			packet_parsing_buf[30] = rx_byte;
			state = RX_STATE_VERIFY_XOR;
			break;

		case RX_STATE_VERIFY_XOR:
			packet_parsing_buf[31] = rx_byte;

			// 1. Verify CRC16 calculated over Bytes 0 to 28 (Total 29 Bytes)
			uint16_t expected_crc = compute_crc16(packet_parsing_buf, 29U);
			uint16_t received_crc = ((uint16_t)packet_parsing_buf[30] << 8) | packet_parsing_buf[29];

			if(expected_crc == received_crc){
				// 2. Verify XOR_ALL checksum calculated over Bytes 0 to 30 (Total 31 Bytes)
				uint8_t expected_xor = compute_xor(packet_parsing_buf, 31U);
				uint8_t received_xor = packet_parsing_buf[31];

				if(expected_xor == received_xor){
					last_bc_packet_tick = osKernelGetTickCount();
					is_bc_link_error    = false;
					host_stats.rx_count++;

					// CRC & XOR Verified: Map incoming commands into fcs_commands
					BC_Data_t bc_data;
					memcpy(&bc_data, &packet_parsing_buf[1], sizeof(BC_Data_t));

					BC_Flags_t bc_flags;
					bc_flags.raw = bc_data.flags;

					fcs_commands.ena_shooting     = bc_flags.bits.ena_shooting ? true : false;
					fcs_commands.gmee             = bc_flags.bits.gmee ? true : false;
					fcs_commands.range_over_1280  = bc_flags.bits.range_over_1280 ? true : false;
					fcs_commands.uoi              = bc_flags.bits.uoi ? true : false;
					fcs_commands.inhibit_shooting = bc_flags.bits.inhibit_shooting ? true : false;
					fcs_commands.wind_sensor_on   = bc_flags.bits.wind_sensor_on ? true : false;
					fcs_commands.bc_on            = bc_flags.bits.bc_on ? true : false;
					fcs_commands.bc_ready         = bc_flags.bits.bc_ready ? true : false;

					// Immediate asynchronous output write to FPGA
					fcs_set_sensors();
				} else {
					host_stats.rx_xor_err++;
				}
			} else {
				host_stats.rx_crc_err++;
			}
			state = RX_STATE_FIND_START;
			break;

		default:
			state = RX_STATE_FIND_START;
			break;
	}
}

/* ========================================================================= */
/*  LOW-LEVEL DMA UART DRIVER                                                */
/* ========================================================================= */

//-----------------------------------------------------------------------------
// Initializes UART synchronization mutex and semaphore
//-----------------------------------------------------------------------------
bool	host_uart_init(UART_HandleTypeDef *huart){
	if(!huart) return false;
	host_ctx.huart = huart;

	host_ctx.tx_mutex = osMutexNew(NULL);
	host_ctx.tx_sem   = osSemaphoreNew(1, 1, NULL);
	host_ctx.rx_sem   = osSemaphoreNew(1, 0, NULL);

	return (host_ctx.tx_mutex != NULL && host_ctx.tx_sem != NULL
	        && host_ctx.rx_sem != NULL);
}

//-----------------------------------------------------------------------------
// Arms circular DMA reception in ReceiveToIdle mode. Only call when the
// driver is idle (RxState READY) - re-arming while BUSY is the race we kill.
//-----------------------------------------------------------------------------
void	host_uart_start_receive(void){
	host_dma_old_pos = 0U;
	(void)HAL_UARTEx_ReceiveToIdle_DMA(host_ctx.huart, host_rx_buf, HOST_RX_BUF_SIZE);
	/* HT IT stays ENABLED: in circular mode Half/Full/Idle events are the
	   polling points that advance the delta cursor, not stop conditions. */
}

//-----------------------------------------------------------------------------
// Sends raw byte buffer via DMA with thread-safety and OS task yield
//-----------------------------------------------------------------------------
bool	host_uart_send_raw(const uint8_t *data, uint16_t len){
	if(len == 0 || len > HOST_TX_BUF_SIZE){
		return false;
	}

	if(osMutexAcquire(host_ctx.tx_mutex, osWaitForever) != osOK){
		return false;
	}

	// Wait for previous DMA TX completion (Yields task)
	if(osSemaphoreAcquire(host_ctx.tx_sem, 100) != osOK){
		osMutexRelease(host_ctx.tx_mutex);
		return false;
	}

	memcpy(host_tx_buf, data, len);

	if(HAL_UART_Transmit_DMA(host_ctx.huart, host_tx_buf, len) != HAL_OK){
		osSemaphoreRelease(host_ctx.tx_sem);
		osMutexRelease(host_ctx.tx_mutex);
		return false;
	}

	osMutexRelease(host_ctx.tx_mutex);
	return true;
}

//-----------------------------------------------------------------------------
// Returns registered active UART handle
//-----------------------------------------------------------------------------
UART_HandleTypeDef*	host_uart_get_handle(void){
	return host_ctx.huart;
}

//-----------------------------------------------------------------------------
// Releases semaphore upon DMA TX completion (Called by central dispatcher)
//-----------------------------------------------------------------------------
void	host_uart_tx_complete_handler(UART_HandleTypeDef *huart){
	if(huart == host_ctx.huart){
		osSemaphoreRelease(host_ctx.tx_sem);
	}
}

//-----------------------------------------------------------------------------
// Push a DMA buffer slice into the SPSC ring; counts drops when full.
//-----------------------------------------------------------------------------
static void	host_rx_ring_push(const uint8_t *src, uint16_t len){
	for(uint16_t i = 0; i < len; i++){
		if((host_rx_wr - host_rx_rd) < HOST_RX_RING_SIZE){
			host_rx_ring[host_rx_wr & (HOST_RX_RING_SIZE - 1U)] = src[i];
			host_rx_wr++;
		} else {
			host_stats.rx_drop++;   /* consumer stalled: byte lost */
		}
	}
}

//-----------------------------------------------------------------------------
// UART ISR body: delta drain of the CIRCULAR DMA buffer into the SPSC ring.
// Size from HAL is the absolute DMA write position (Half/Full/Idle events).
// No re-arm here (reception never stops), no parsing, no FPGA access,
// no OS calls beyond ISR-safe semaphore release (FreeRTOS ISR rules).
//-----------------------------------------------------------------------------
void	host_uart_rx_event_handler(UART_HandleTypeDef *huart, uint16_t Size){
	if(huart == host_ctx.huart){
		uint16_t pos   = (Size > HOST_RX_BUF_SIZE) ? HOST_RX_BUF_SIZE : Size;
		uint16_t old   = host_dma_old_pos;

		if(pos != old){
			if(pos > old){
				host_rx_ring_push(&host_rx_buf[old], (uint16_t)(pos - old));
			} else {
				/* buffer wrap (Full event or idle right after wrap) */
				host_rx_ring_push(&host_rx_buf[old], (uint16_t)(HOST_RX_BUF_SIZE - old));
				if(pos > 0U){
					host_rx_ring_push(&host_rx_buf[0], pos);
				}
			}
			host_dma_old_pos = pos;
			/* Wake the consumer task immediately (ISR-safe in CMSIS-RTOS2) */
			osSemaphoreRelease(host_ctx.rx_sem);
		}
	}
}

//-----------------------------------------------------------------------------
// Task-context drain: parses all bytes queued by the UART ISR.
// Called by fcs_task right after host_rx_wait() returns.
//-----------------------------------------------------------------------------
void	host_process_rx_pending(void){
	while(host_rx_rd != host_rx_wr){
		uint8_t byte = host_rx_ring[host_rx_rd & (HOST_RX_RING_SIZE - 1U)];
		host_rx_rd++;
		host_process_rx_byte(byte);
	}
}

//-----------------------------------------------------------------------------
// Blocks the caller until the UART ISR queues received bytes or the timeout
// expires. Used by fcs_task as combined event-wait / period-delay primitive.
//-----------------------------------------------------------------------------
osStatus_t	host_rx_wait(uint32_t timeout_ticks){
	if(host_ctx.rx_sem == NULL){
		return osErrorResource;
	}
	return osSemaphoreAcquire(host_ctx.rx_sem, timeout_ticks);
}

//-----------------------------------------------------------------------------
// RX guard: re-arms one-shot DMA reception if it was lost (e.g. after an
// UART error path). Called from fcs_task periodic section (50 Hz).
//-----------------------------------------------------------------------------
void	host_rx_guard(void){
	if(host_ctx.huart == NULL){
		return;
	}
	if(host_ctx.huart->RxState == HAL_UART_STATE_READY){
		host_uart_start_receive(); /* Idle DMA reception was never armed */
	}
}

//-----------------------------------------------------------------------------
// Hardware error recovery (Called by central dispatcher)
//-----------------------------------------------------------------------------
void	host_uart_error_handler(UART_HandleTypeDef *huart){
	if(huart == host_ctx.huart){
		/* RX-only abort: an ORE/noise burst on receive must NOT kill an
		   in-flight TX transfer, and tx_sem must stay held - the TC interrupt
		   of the live transmitter releases it. HAL_UART_AbortReceive stops
		   only the RX DMA stream (DMAR + hdmarx), UART TX is untouched. */
		HAL_UART_AbortReceive(huart);
		__HAL_UART_CLEAR_OREFLAG(huart);
		host_uart_start_receive();  /* resets host_dma_old_pos */
	}
}

/* ========================================================================= */
/*  HIGH-LEVEL FCS PROTOCOL PACKING                                          */
/* ========================================================================= */

//-----------------------------------------------------------------------------
// Encodes FCS state into 32-byte packet and starts thread-safe DMA transmission
//-----------------------------------------------------------------------------
void	host_send_msb_packet(const FCS_State_t *state){
	if(!state || state->is_link_error){
		return;
	}

	MSB_Packet_t packet;
	MSB_Data_t   data;
	MSB_Flags1_t flags1;
	MSB_Flags2_t flags2;

	memset(&packet, 0, sizeof(MSB_Packet_t));
	memset(&data, 0, sizeof(MSB_Data_t));
	flags1.raw = 0U;
	flags2.raw = 0U;

	// 1. Target Distance: 1 LSB = 5m (Force 0 if SRD is inactive)
	if(state->srd){
		data.distance = state->distance_meters / 5U;
	} else {
		data.distance = 0U;
	}

	// 2. Active Ammunition Type (4 bits)
	data.ammo_type = (uint8_t)state->ammo_type & 0x0FU;

	// 3. Flags Part 1 (Byte 3)
	flags1.bits.cc    = state->cc ? 1U : 0U;
	flags1.bits.dc    = state->dc ? 1U : 0U;
	flags1.bits.srd   = state->srd ? 1U : 0U;
	flags1.bits.bc_en = state->bc_en ? 1U : 0U;
	flags1.bits.rl    = state->rl ? 1U : 0U;
	flags1.bits.ws    = state->ws ? 1U : 0U;
	flags1.bits.pscc  = state->pscc ? 1U : 0U;
	flags1.bits.rfu1  = 0U;
	data.flags1       = flags1.raw;

	// 4. Flags Part 2 (Byte 4)
	flags2.bits.k1         = state->k1 ? 1U : 0U;
	flags2.bits.btn_cannon = state->btn_cannon ? 1U : 0U;
	flags2.bits.rf         = state->rf ? 1U : 0U;
	flags2.bits.ur         = state->ur ? 1U : 0U;
	flags2.bits.rem        = state->rem ? 1U : 0U;
	flags2.bits.df         = state->df ? 1U : 0U;
	flags2.bits.scf_on     = state->scf_on ? 1U : 0U;
	flags2.bits.scf_on_add = state->scf_on_add ? 1U : 0U;
	data.flags2            = flags2.raw;

	// 5. Build generic frame layout
	packet.start = MSB_START_BYTE_MSB; // 0xAA Header
	memcpy(packet.data, &data, MSB_DATA_SIZE);

	// 6. Calculate CRC-16-CCITT over Bytes 0 to 28 (Total 29 Bytes)
	uint16_t crc_val = compute_crc16((uint8_t*)&packet, 29U);
	packet.crc_l     = (uint8_t)(crc_val & 0x00FFU);
	packet.crc_h     = (uint8_t)((crc_val >> 8) & 0x00FFU);

	// 7. Calculate XOR_ALL over Bytes 0 to 30 (Total 31 Bytes)
	packet.xor_all = compute_xor((uint8_t*)&packet, 31U);

	// 8. Thread-safe non-blocking DMA transmission
	if(host_uart_send_raw((const uint8_t*)&packet, MSB_PACKET_SIZE) == true){
		host_stats.tx_count++;
	}
}

/* ========================================================================= */
/*  HAL RX EVENT CALLBACK                                                    */
/* ========================================================================= */

//-----------------------------------------------------------------------------
// HAL RX Event (Idle line detected or buffer filled)
//-----------------------------------------------------------------------------
void	HAL_UARTEx_RxEventCallback(UART_HandleTypeDef *huart, uint16_t Size){
	if(huart->Instance == USART2){
		host_uart_rx_event_handler(huart, Size);
	}
}
