#pragma once
// Queues for the hub test that hold their items in order. One thread: nothing waits or locks.
#include <string.h>
#include "freertos/FreeRTOS.h"
typedef struct {
  uint8_t *storage;
  UBaseType_t length;
  UBaseType_t item_size;
  UBaseType_t head;
  UBaseType_t count;
} StaticQueue_t;
typedef StaticQueue_t *QueueHandle_t;
static inline QueueHandle_t xQueueCreateStatic(UBaseType_t length, UBaseType_t item_size, uint8_t *storage,
                                               StaticQueue_t *queue) {
  queue->storage = storage;
  queue->length = length;
  queue->item_size = item_size;
  queue->head = 0;
  queue->count = 0;
  return queue;
}
static inline BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t ticks) {
  if (q->count == q->length)
    return pdFALSE;
  memcpy(q->storage + ((q->head + q->count) % q->length) * q->item_size, item, q->item_size);
  q->count++;
  return pdTRUE;
}
static inline BaseType_t xQueueReceive(QueueHandle_t q, void *item, TickType_t ticks) {
  if (q->count == 0)
    return pdFALSE;
  memcpy(item, q->storage + q->head * q->item_size, q->item_size);
  q->head = (q->head + 1) % q->length;
  q->count--;
  return pdTRUE;
}
static inline UBaseType_t uxQueueMessagesWaiting(QueueHandle_t q) { return q->count; }
static inline BaseType_t xQueueReset(QueueHandle_t q) {
  q->head = 0;
  q->count = 0;
  return pdPASS;
}
