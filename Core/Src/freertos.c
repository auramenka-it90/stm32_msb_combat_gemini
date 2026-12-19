/* USER CODE BEGIN Header */
/**
  ******************************************************************************
  * File Name          : freertos.c
  * Description        : Code for FreeRTOS applications (combat).
  *                      Optimized Task Stacks, Diagnostics, and Deterministic Timing.
  *                      All comments in ASCII English.
  ******************************************************************************
  * @attention
  *
  * Copyright (c) 2026 STMicroelectronics.
  * All rights reserved.
  *
  * This software is licensed under terms that can be found in the LICENSE file
  * in the root directory of this software component.
  * If no LICENSE file comes with this software, it is provided AS-IS.
  *
  ******************************************************************************
  */
/* USER CODE END Header */

/* Includes ------------------------------------------------------------------*/
#include "FreeRTOS.h"
#include "task.h"
#include "main.h"
#include "cmsis_os.h"

/* Private includes ----------------------------------------------------------*/
/* USER CODE BEGIN Includes */
#include "board_support_package.h"
#include "pin_mgmt.h"
#include "terminal.h"
#include "fpga_control.h"
#include "fcs.h"
/* USER CODE END Includes */

/* Private typedef -----------------------------------------------------------*/
/* USER CODE BEGIN PTD */

/* USER CODE END PTD */

/* Private define ------------------------------------------------------------*/
/* USER CODE BEGIN PD */
/* Synchronization flag to release tasks after hardware POST */
#define TASK_START_FLAG 0x01U
/* USER CODE END PD */

/* Private macro -------------------------------------------------------------*/
/* USER CODE BEGIN PM */

/* USER CODE END PM */

/* Private variables ---------------------------------------------------------*/
/* USER CODE BEGIN Variables */
uint32_t fcs_task_counter = 0;
/* USER CODE END Variables */
/* Definitions for defaultTask */
osThreadId_t defaultTaskHandle;
const osThreadAttr_t defaultTask_attributes = {
  .name = "defaultTask",
  .stack_size = 1024 * 4,
  .priority = (osPriority_t) osPriorityAboveNormal,
};
/* Definitions for TerminalTask */
osThreadId_t TerminalTaskHandle;
const osThreadAttr_t TerminalTask_attributes = {
  .name = "TerminalTask",
  .stack_size = 1024 * 4,
  .priority = (osPriority_t) osPriorityNormal,
};
/* Definitions for TemperatureTask */
osThreadId_t TemperatureTaskHandle;
const osThreadAttr_t TemperatureTask_attributes = {
  .name = "TemperatureTask",
  .stack_size = 1024 * 4,
  .priority = (osPriority_t) osPriorityNormal,//osPriorityLow,
};

/* Private function prototypes -----------------------------------------------*/
/* USER CODE BEGIN FunctionPrototypes */

/* USER CODE END FunctionPrototypes */

void StartDefaultTask(void *argument);
void StartTerminalTask(void *argument);
void StartTemperatureTask(void *argument);

void MX_FREERTOS_Init(void); /* (MISRA C 2004 rule 8.1) */

/**
  * @brief  FreeRTOS initialization
  * @param  None
  * @retval None
  */
void MX_FREERTOS_Init(void) {
  /* USER CODE BEGIN Init */

  /* USER CODE END Init */

  /* USER CODE BEGIN RTOS_MUTEX */
  /* add mutexes, ... */
  /* USER CODE END RTOS_MUTEX */

  /* USER CODE BEGIN RTOS_SEMAPHORES */
  /* add semaphores, ... */
  /* USER CODE END RTOS_SEMAPHORES */

  /* USER CODE BEGIN RTOS_TIMERS */
  /* start timers, add new ones, ... */
  /* USER CODE END RTOS_TIMERS */

  /* USER CODE BEGIN RTOS_QUEUES */
  /* add queues, ... */
  /* USER CODE END RTOS_QUEUES */

  /* Create the thread(s) */
  /* creation of defaultTask */
  defaultTaskHandle = osThreadNew(StartDefaultTask, NULL, &defaultTask_attributes);

  /* creation of TerminalTask */
  TerminalTaskHandle = osThreadNew(StartTerminalTask, NULL, &TerminalTask_attributes);

  /* creation of TemperatureTask */
  TemperatureTaskHandle = osThreadNew(StartTemperatureTask, NULL, &TemperatureTask_attributes);

  /* USER CODE BEGIN RTOS_THREADS */
  /* add threads, ... */
  /* USER CODE END RTOS_THREADS */

  /* USER CODE BEGIN RTOS_EVENTS */
  /* add events, ... */
  /* USER CODE END RTOS_EVENTS */

}

/* USER CODE BEGIN Header_StartDefaultTask */
/**
  * @brief  Function implementing the defaultTask thread.
  * @param  argument: Not used
  * @retval None
  */
/* USER CODE END Header_StartDefaultTask */
void StartDefaultTask(void *argument)
{
  /* USER CODE BEGIN StartDefaultTask */

	/* 1. Run board-level POST and hardware initialization */
	init_hardware();

	/* 2. Cascade start background tasks based on diagnostic results */
	if (test_status_hardware(_B_FAULT_TERMINAL_)) {
		osThreadFlagsSet(TerminalTaskHandle, TASK_START_FLAG);
	}

	if (test_status_hardware(_B_FAULT_PINS_)) {
		osThreadFlagsSet(TemperatureTaskHandle, TASK_START_FLAG);
	}

	/* 3. Operational Branch vs Error Loop */
	if (get_status_hardware() == _B_TEST_HARDWARE_SUCCESS_) {
		/* All hardware tests passed: Enter main FCS real-time loop */
		for (;;) {
			/* ========================================================= */
			/* TEST PULSE 10 us FOR OSCILLOSCOPE ON TP2 (PC1)           */
			/* ========================================================= */
			/*
			PIN_Set_F(&pin_tp2);  TP2 -> HIGH (1)
			delay_us(10);  Exactly 10 microseconds via DWT
			PIN_Reset_F(&pin_tp2);  TP2 -> LOW (0)
			 */

			fcs_task();              /* 20 ms periodic FCS execution (50 Hz) */
			++fcs_task_counter;
			PIN_Toggle_F(&pin_tp1);   /* Fast Test Point 1 heartbeat toggle */
		}
	} else {
		/* Hardware fault detected: blink on-board LED only.
		   FPGA is not touched here - it may be the faulty unit itself. */
		for (;;) {
			PIN_Set_F(&pin_led_green);
			osDelay(500);
			PIN_Reset_F(&pin_led_green);
			osDelay(500);
		}
	}
  /* USER CODE END StartDefaultTask */
}

/* USER CODE BEGIN Header_StartTerminalTask */
/**
* @brief Function implementing the TerminalTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartTerminalTask */
void StartTerminalTask(void *argument)
{
  /* USER CODE BEGIN StartTerminalTask */
	/* Wait for authorization flag from defaultTask. Sleeps with 0% CPU load. */
	osThreadFlagsWait(TASK_START_FLAG, osFlagsWaitAny, osWaitForever);

	/* Infinite loop */
	for (;;) {
		terminal_task();
	}
  /* USER CODE END StartTerminalTask */
}

/* USER CODE BEGIN Header_StartTemperatureTask */
/**
* @brief Function implementing the TemperatureTask thread.
* @param argument: Not used
* @retval None
*/
/* USER CODE END Header_StartTemperatureTask */
void StartTemperatureTask(void *argument)
{
  /* USER CODE BEGIN StartTemperatureTask */
	static uint32_t last_wake_time = 0;

	/* Wait for authorization flag from defaultTask */
	osThreadFlagsWait(TASK_START_FLAG, osFlagsWaitAny, osWaitForever);
	last_wake_time = osKernelGetTickCount();

	/* Infinite loop (Deterministic 100 ms rate) */
	for (;;) {
		/* Updates global cpu_temperature internally */
		Read_Temperature();

		last_wake_time += (100U * osKernelGetTickFreq()) / 1000U;

		/* Guard against burst catch-up if a long stall (e.g. Flash write)
		   pushed current tick past last_wake_time (wrap-safe signed delta). */
		if ((osKernelGetTickCount() - last_wake_time) < (1UL << 31)) {
			last_wake_time = osKernelGetTickCount() + (100U * osKernelGetTickFreq()) / 1000U;
		}

		osDelayUntil(last_wake_time);
	}
  /* USER CODE END StartTemperatureTask */
}

/* Private application code --------------------------------------------------*/
/* USER CODE BEGIN Application */

/* USER CODE END Application */
