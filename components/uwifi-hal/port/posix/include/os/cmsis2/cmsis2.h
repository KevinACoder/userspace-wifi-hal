/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * CMSIS-RTOS2 API subset used by the LinuxKPI-compatible driver layer,
 * implemented on POSIX threads.  The HAL's imported LinuxKPI core reaches the
 * OS only through this API, so a second RTOS backend can replace this file
 * without touching the core or the driver.
 *
 * Ticks are milliseconds (1 tick = 1 ms), matching osKernelGetTickCount().
 */
#ifndef UWIFI_POSIX_CMSIS2_H
#define UWIFI_POSIX_CMSIS2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
	osOK = 0,
	osError = 1,
	osErrorTimeout = 2,
	osErrorResource = 3,
	osErrorParameter = 4,
	osErrorNoMemory = 5,
	osErrorISR = 6,
	osErrorISRRecursive = 7,
	osErrorPriority = 8,
	osErrorNoMemory2 = 9,
	osErrorUnsupported = 10,
} osStatus_t;

typedef enum {
	osThreadInactive = 0,
	osThreadReady = 1,
	osThreadRunning = 2,
	osThreadBlocked = 3,
	osThreadTerminated = 4,
	osThreadError = 5,
} osThreadState_t;

typedef enum {
	osPriorityNone = 0,
	osPriorityIdle = 1,
	osPriorityLow = 8,
	osPriorityBelowNormal = 16,
	osPriorityNormal = 24,
	osPriorityAboveNormal = 32,
	osPriorityHigh = 40,
	osPriorityRealtime = 48,
} osPriority_t;

typedef enum {
	osTimerOnce = 0,
	osTimerPeriodic = 1,
} osTimerType_t;

struct os_thread;
struct os_mutex;
struct os_semaphore;
struct os_timer;
struct os_message_queue;

typedef struct os_thread		*osThreadId_t;
typedef struct os_mutex			*osMutexId_t;
typedef struct os_semaphore		*osSemaphoreId_t;
typedef struct os_timer			*osTimerId_t;
typedef struct os_message_queue		*osMessageQueueId_t;

typedef void (*osThreadFunc_t)(void *argument);
typedef void (*osTimerFunc_t)(void *argument);

typedef struct {
	const char	*name;
	uint32_t	attr_bits;
	void		*cb_mem;
	uint32_t	cb_size;
	void		*stack_mem;
	uint32_t	stack_size;
	osPriority_t	priority;
	uint32_t	tz_module;
	uint32_t	reserved;
} osThreadAttr_t;

typedef struct {
	const char	*name;
	uint32_t	attr_bits;
	void		*cb_mem;
	uint32_t	cb_size;
} osMutexAttr_t;

typedef struct {
	const char	*name;
	uint32_t	attr_bits;
	void		*cb_mem;
	uint32_t	cb_size;
} osSemaphoreAttr_t;

typedef struct {
	const char	*name;
	uint32_t	attr_bits;
	void		*cb_mem;
	uint32_t	cb_size;
} osTimerAttr_t;

typedef struct {
	const char	*name;
	uint32_t	attr_bits;
	void		*cb_mem;
	uint32_t	cb_size;
} osMessageQueueAttr_t;

#define osWaitForever		0xFFFFFFFFu

#define osMutexRecursive	0x00000001u
#define osMutexPrioInherit	0x00000002u
#define osMutexRobust		0x00000008u

/* Kernel */
osStatus_t	osKernelInitialize(void);
osStatus_t	osKernelGetState(void);
uint32_t	osKernelGetTickCount(void);
osStatus_t	osDelay(uint32_t ticks);

/* Threads */
osThreadId_t	osThreadNew(osThreadFunc_t func, void *argument,
		    const osThreadAttr_t *attr);
osThreadId_t	osThreadGetId(void);
const char	*osThreadGetName(osThreadId_t thread_id);
osThreadState_t	osThreadGetState(osThreadId_t thread_id);
osStatus_t	osThreadSetPriority(osThreadId_t thread_id,
		    osPriority_t priority);
osStatus_t	osThreadYield(void);
osStatus_t	osThreadTerminate(osThreadId_t thread_id);

/* Mutexes */
osMutexId_t	osMutexNew(const osMutexAttr_t *attr);
osStatus_t	osMutexAcquire(osMutexId_t mutex_id, uint32_t timeout);
osStatus_t	osMutexRelease(osMutexId_t mutex_id);
osStatus_t	osMutexDelete(osMutexId_t mutex_id);
osThreadId_t	osMutexGetOwner(osMutexId_t mutex_id);

/* Semaphores */
osSemaphoreId_t	osSemaphoreNew(uint32_t max_count, uint32_t initial_count,
		    const osSemaphoreAttr_t *attr);
osStatus_t	osSemaphoreAcquire(osSemaphoreId_t semaphore_id,
		    uint32_t timeout);
osStatus_t	osSemaphoreRelease(osSemaphoreId_t semaphore_id);
osStatus_t	osSemaphoreDelete(osSemaphoreId_t semaphore_id);

/* Timers */
osTimerId_t	osTimerNew(osTimerFunc_t func, osTimerType_t type,
		    void *argument, const osTimerAttr_t *attr);
osStatus_t	osTimerStart(osTimerId_t timer_id, uint32_t ticks);
osStatus_t	osTimerStop(osTimerId_t timer_id);
osStatus_t	osTimerDelete(osTimerId_t timer_id);

/* Message queues */
osMessageQueueId_t osMessageQueueNew(uint32_t msg_count, uint32_t msg_size,
		    const osMessageQueueAttr_t *attr);
osStatus_t	osMessageQueuePut(osMessageQueueId_t mq_id,
		    const void *msg_ptr, uint8_t msg_prio, uint32_t timeout);
osStatus_t	osMessageQueueGet(osMessageQueueId_t mq_id, void *msg_ptr,
		    uint8_t *msg_prio, uint32_t timeout);
uint32_t	osMessageQueueGetCount(osMessageQueueId_t mq_id);
osStatus_t	osMessageQueueDelete(osMessageQueueId_t mq_id);

/* Project extensions used by the LinuxKPI core (CMSIS-RTOS2 ext shape). */
typedef uint32_t os_critical_state_t;
os_critical_state_t	osCriticalEnter(void);
void			osCriticalExit(os_critical_state_t state);
void			*osMemoryAlloc(size_t size);
void			osMemoryFree(void *ptr);

#ifdef __cplusplus
}
#endif

#endif /* UWIFI_POSIX_CMSIS2_H */
