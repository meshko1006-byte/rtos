#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

/* Параметри варіанту 12 */
#define VARIANT_IDX         12
#define VARIANT_NTASKS      3
#define VARIANT_BURST_N     2
#define TLS_IDX_CONTEXT     0   /* V1 */
#define TLS_IDX_PROFILE     1   /* V2 */
#define BASE_DELAY_MS       90
#define STEP_DELAY_MS       7

#define MAX_BURST_BUF       10  /* До 10 рядків згідно з умовою */

typedef enum {
    MODE_DELAY = 0,
    MODE_BUSY = 1
} run_mode_t;

typedef struct {
    char name[12];                  /* Ім'я задачі ("T12_0" тощо) */
    uint32_t iter;                  /* Номер ітерації (1..Ni) */
    uint32_t checksum;              /* Контрольна сума CRC8_SAE_J1850 */
    uint32_t seed;                  /* Початкове "зерно" (IDX = 12) */
    uint32_t delayTicksOrCycles;    /* Затримка в тіках або цикли */
    char line1[MAX_BURST_BUF][64];  /* Буфер рядків для burst логів */
    char line2[MAX_BURST_BUF][64];  /* Додатковий буфер згідно структури */
    uint8_t bcnt;                   /* Скільки рядків накопичено */
} task_context_t;

typedef struct {
    run_mode_t mode;                /* delay або busy */
    uint8_t burstMode;              /* Кількість рядків для пакетного виводу (B = 2) */
    uint32_t baseDelayMs;           /* Базова затримка для delay (90 мс) */
    uint32_t baseCycles;            /* Базові цикли для busy */
    uint8_t step;                   /* Крок зміни параметрів між задачами (7 мс) */
} profile_t;

/* М'ютекс для синхронізації виводу в консоль (thread-safe stdio) */
static SemaphoreHandle_t xPrintMutex = NULL;

/* Розрахунок CRC8_SAE_J1850 (поліном 0x1D, init 0xFF, xorOut 0xFF) */
static uint8_t crc8_sae_j1850_update(uint8_t crc, const uint8_t* data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; bit++) {
            if (crc & 0x80) {
                crc = (uint8_t)((crc << 1) ^ 0x1D);
            }
            else {
                crc = (uint8_t)(crc << 1);
            }
        }
    }
    return crc;
}

/* Обчислення контрольної суми по двох змінних: iter та seed */
static uint32_t calc_task_checksum(uint32_t iter, uint32_t seed)
{
    uint8_t crc = 0xFF;
    crc = crc8_sae_j1850_update(crc, (const uint8_t*)&iter, sizeof(iter));
    crc = crc8_sae_j1850_update(crc, (const uint8_t*)&seed, sizeof(seed));
    return (uint32_t)(crc ^ 0xFF);
}

/* Скидання накопиченого burst-буфера в консоль (бере дані напряму з TLS) */
static void burst_flush(void)
{
    task_context_t* ctx = (task_context_t*)pvTaskGetThreadLocalStoragePointer(NULL, TLS_IDX_CONTEXT);
    if (ctx == NULL || ctx->bcnt == 0) {
        return;
    }

    if (xPrintMutex != NULL) {
        xSemaphoreTake(xPrintMutex, portMAX_DELAY);
    }

    for (uint8_t k = 0; k < ctx->bcnt; k++) {
        printf("%s\n", ctx->line1[k]);
        if (ctx->line2[k][0] != '\0') {
            printf("%s\n", ctx->line2[k]);
        }
    }
    fflush(stdout);

    if (xPrintMutex != NULL) {
        xSemaphoreGive(xPrintMutex);
    }

    ctx->bcnt = 0;
}

/* Логування однієї ітерації з урахуванням burstMode */
static void tls_log_iteration(TickType_t tick)
{
    task_context_t* ctx = (task_context_t*)pvTaskGetThreadLocalStoragePointer(NULL, TLS_IDX_CONTEXT);
    profile_t* prof = (profile_t*)pvTaskGetThreadLocalStoragePointer(NULL, TLS_IDX_PROFILE);

    if (ctx == NULL || prof == NULL) {
        return;
    }

    if (prof->burstMode <= 1) {
        /* Звичайний режим без накопичення */
        if (xPrintMutex != NULL) {
            xSemaphoreTake(xPrintMutex, portMAX_DELAY);
        }
        printf("[Task %s] Tick: %lu Iter: %lu Sum: 0x%08X\n",
            ctx->name,
            (unsigned long)tick,
            (unsigned long)ctx->iter,
            (unsigned int)ctx->checksum);
        fflush(stdout);
        if (xPrintMutex != NULL) {
            xSemaphoreGive(xPrintMutex);
        }
    }
    else {
        /* Пакетний режим (burst): накопичуємо до prof->burstMode рядків */
        uint8_t idx = ctx->bcnt;
        if (idx < MAX_BURST_BUF) {
            snprintf(ctx->line1[idx], sizeof(ctx->line1[idx]),
                "[Task %s] Tick: %lu Iter: %lu Sum: 0x%08X",
                ctx->name,
                (unsigned long)tick,
                (unsigned long)ctx->iter,
                (unsigned int)ctx->checksum);
            ctx->line2[idx][0] = '\0';
            ctx->bcnt++;
        }

        if (ctx->bcnt >= prof->burstMode) {
            burst_flush();
        }
    }
}

/* Короткий цикл активного очікування (для сумісності з режимом MODE_BUSY) */
static void busy_loop(uint32_t cycles)
{
    volatile uint32_t count = cycles;
    while (count > 0) {
        count--;
    }
}

/* Робоча задача */
static void vWorker(void* arg)
{
    int i = (int)(uintptr_t)arg;

    /* 2.а.ii. Виділення та ініціалізація TaskContext і Profile у купі FreeRTOS */
    task_context_t* ctx = (task_context_t*)pvPortMalloc(sizeof(task_context_t));
    profile_t* prof = (profile_t*)pvPortMalloc(sizeof(profile_t));

    configASSERT(ctx != NULL);
    configASSERT(prof != NULL);

    memset(ctx, 0, sizeof(task_context_t));
    memset(prof, 0, sizeof(profile_t));

    /* Заповнення профілю (варіант 12: delay, burst=2, base=90ms, step=7) */
    prof->mode = MODE_DELAY;
    prof->burstMode = VARIANT_BURST_N;
    prof->baseDelayMs = BASE_DELAY_MS;
    prof->baseCycles = 0;
    prof->step = STEP_DELAY_MS;

    /* Заповнення контексту задачі */
    snprintf(ctx->name, sizeof(ctx->name), "T%02d_%d", VARIANT_IDX, i);
    ctx->iter = 0;
    ctx->seed = VARIANT_IDX;
    ctx->checksum = calc_task_checksum(ctx->iter, ctx->seed);
    ctx->delayTicksOrCycles = pdMS_TO_TICKS(prof->baseDelayMs + (uint32_t)(prof->step * i));
    ctx->bcnt = 0;

    /* 2.а.iii. Збереження вказівників у TLS-слоти V1=0 та V2=1 */
    vTaskSetThreadLocalStoragePointer(NULL, TLS_IDX_CONTEXT, (void*)ctx);
    vTaskSetThreadLocalStoragePointer(NULL, TLS_IDX_PROFILE, (void*)prof);

    /* 3.а.i. Кількість ітерацій: Ni = 10 * Ntasks + IDX = 10 * 3 + 12 = 42 */
    const uint32_t Ni = 10 * VARIANT_NTASKS + VARIANT_IDX;

    for (uint32_t step = 0; step < Ni; step++) {
        /* 3.а.ii. Збільшення лічильника ітерацій */
        ctx->iter++;

        /* 3.а.iii. Оновлення контрольної суми CRC8_SAE_J1850 */
        ctx->checksum = calc_task_checksum(ctx->iter, ctx->seed);

        /* 3.b - 3.c. Накопичення та пакетний вивід логу */
        tls_log_iteration(xTaskGetTickCount());

        /* 3.d. Затримка згідно з режимом */
        if (prof->mode == MODE_DELAY) {
            vTaskDelay(ctx->delayTicksOrCycles);
        }
        else {
            busy_loop(ctx->delayTicksOrCycles);
        }
    }

    /* 4.а. Вивести залишки логів із буфера */
    burst_flush();

    /* 4.b. Повідомлення про завершення задачі */
    if (xPrintMutex != NULL) {
        xSemaphoreTake(xPrintMutex, portMAX_DELAY);
    }
    printf("Task finished Task #%d (%s)\n", i, ctx->name);
    fflush(stdout);
    if (xPrintMutex != NULL) {
        xSemaphoreGive(xPrintMutex);
    }

    /* Очищення TLS-вказівників та звільнення пам'яті */
    vTaskSetThreadLocalStoragePointer(NULL, TLS_IDX_CONTEXT, NULL);
    vTaskSetThreadLocalStoragePointer(NULL, TLS_IDX_PROFILE, NULL);
    vPortFree(ctx);
    vPortFree(prof);

    /* 4.d. Видалення задачі */
    vTaskDelete(NULL);
}

/* Точка входу, яку викликає стандартний main.c */
void main_blinky(void)
{
    xPrintMutex = xSemaphoreCreateMutex();
    configASSERT(xPrintMutex != NULL);

    /* 1. Створення Ntasks = 3 задач за варіантом 12 */
    for (int i = 0; i < VARIANT_NTASKS; ++i) {
        BaseType_t res = xTaskCreate(
            vWorker,
            "Task",
            1024,
            (void*)(uintptr_t)i,
            1,
            NULL
        );
        configASSERT(res == pdPASS);
    }

    vTaskStartScheduler();

    for (;;) {
    }
}