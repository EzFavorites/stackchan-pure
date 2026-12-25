#include "audio_queue.h"
#include "audio_priority.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static audio_queue_item_t item(app_audio_priority_t prio, const char *phrase)
{
    audio_queue_item_t it;
    memset(&it, 0, sizeof(it));
    it.priority = prio;
    strncpy(it.phrase, phrase, sizeof(it.phrase) - 1);
    return it;
}

static int pop_phrase(audio_queue_t *q, char *out, size_t cap)
{
    audio_queue_item_t it;
    if (!audio_queue_pop(q, &it)) return 0;
    strncpy(out, it.phrase, cap - 1);
    out[cap - 1] = '\0';
    return 1;
}

/* Priority ranks mirror stackchan_core::voice::Priority (repr(u8)). */
static void test_priority_order(void)
{
    check((int)APP_AUDIO_PRIORITY_BACKGROUND == 0, "Background == 0");
    check((int)APP_AUDIO_PRIORITY_NORMAL == 1, "Normal == 1");
    check((int)APP_AUDIO_PRIORITY_IMPORTANT == 2, "Important == 2");
    check((int)APP_AUDIO_PRIORITY_CRITICAL == 3, "Critical == 3");

    check(!audio_queue_should_preempt(APP_AUDIO_PRIORITY_NORMAL,
                                      APP_AUDIO_PRIORITY_NORMAL),
          "same rank does not preempt");
    check(audio_queue_should_preempt(APP_AUDIO_PRIORITY_IMPORTANT,
                                     APP_AUDIO_PRIORITY_NORMAL),
          "higher rank preempts");
    check(audio_queue_should_preempt(APP_AUDIO_PRIORITY_NORMAL,
                                     APP_AUDIO_PRIORITY_BACKGROUND),
          "Normal preempts idle (Background)");
}

/* Phrase -> priority contract: barge-in chirps are IMPORTANT (preempt a
 * playing normal reply), baked TTS phrases and the probe stay NORMAL. */
static void test_phrase_priority_mapping(void)
{
    check(app_audio_priority_for_phrase("wake_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "wake_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("pickup_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "pickup_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("startle_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "startle_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("low_battery_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "low_battery_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("camera_mode_entered_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "camera_mode_entered_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("camera_mode_exited_chirp") == APP_AUDIO_PRIORITY_IMPORTANT,
          "camera_mode_exited_chirp is IMPORTANT");
    check(app_audio_priority_for_phrase("greeting") == APP_AUDIO_PRIORITY_NORMAL,
          "greeting is NORMAL");
    check(app_audio_priority_for_phrase("acknowledge_name") == APP_AUDIO_PRIORITY_NORMAL,
          "acknowledge_name is NORMAL");
    check(app_audio_priority_for_phrase("battery_low") == APP_AUDIO_PRIORITY_NORMAL,
          "battery_low is NORMAL");
    check(app_audio_priority_for_phrase("__probe__") == APP_AUDIO_PRIORITY_NORMAL,
          "__probe__ is NORMAL");
    check(app_audio_priority_for_phrase(NULL) == APP_AUDIO_PRIORITY_NORMAL,
          "NULL phrase is NORMAL");
    check(app_audio_priority_for_phrase("unknown_phrase") == APP_AUDIO_PRIORITY_NORMAL,
          "unknown phrase is NORMAL");
}

/* IMPORTANT preempts an in-flight NORMAL slot (the barge-in contract). */
static void test_important_preempts_normal(void)
{
    check(audio_queue_should_preempt(APP_AUDIO_PRIORITY_IMPORTANT,
                                     APP_AUDIO_PRIORITY_NORMAL),
          "IMPORTANT preempts NORMAL in-flight");
    check(!audio_queue_should_preempt(APP_AUDIO_PRIORITY_NORMAL,
                                      APP_AUDIO_PRIORITY_IMPORTANT),
          "NORMAL does not preempt IMPORTANT in-flight");
    check(audio_queue_should_preempt(APP_AUDIO_PRIORITY_CRITICAL,
                                     APP_AUDIO_PRIORITY_IMPORTANT),
          "CRITICAL preempts IMPORTANT in-flight");
}

/* Same-priority enqueue is FIFO; pop returns oldest first. */
static void test_fifo_same_priority(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    audio_queue_item_t a = item(APP_AUDIO_PRIORITY_NORMAL, "a");
    audio_queue_item_t b = item(APP_AUDIO_PRIORITY_NORMAL, "b");
    audio_queue_item_t c = item(APP_AUDIO_PRIORITY_NORMAL, "c");
    check(audio_queue_push(&q, &a, NULL), "push a");
    check(audio_queue_push(&q, &b, NULL), "push b");
    check(audio_queue_push(&q, &c, NULL), "push c");
    check(audio_queue_len(&q) == 3, "len == 3");

    char out[32];
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "a") == 0, "first pop is a");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "b") == 0, "second pop is b");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "c") == 0, "third pop is c");
    check(!pop_phrase(&q, out, sizeof(out)), "empty pop returns false");
}

/* Higher rank is dequeued first; ties stay oldest-first. */
static void test_pop_highest_priority(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    audio_queue_item_t bg1 = item(APP_AUDIO_PRIORITY_BACKGROUND, "bg1");
    audio_queue_item_t n1 = item(APP_AUDIO_PRIORITY_NORMAL, "n1");
    audio_queue_item_t n2 = item(APP_AUDIO_PRIORITY_NORMAL, "n2");
    audio_queue_item_t imp = item(APP_AUDIO_PRIORITY_IMPORTANT, "imp1");
    check(audio_queue_push(&q, &n1, NULL), "push n1");
    check(audio_queue_push(&q, &imp, NULL), "push imp");
    check(audio_queue_push(&q, &n2, NULL), "push n2");
    check(audio_queue_push(&q, &bg1, NULL), "push bg1");
    check(audio_queue_len(&q) == 4, "queue full at 4");

    char out[32];
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "imp1") == 0, "Important first");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "n1") == 0, "Normal oldest second");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "n2") == 0, "Normal newest third");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "bg1") == 0, "Background last");
    check(audio_queue_len(&q) == 0, "queue empty");
}

/* Queue full: non-Critical incoming is dropped, existing items untouched. */
static void test_full_drops_non_critical(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    for (int i = 0; i < AUDIO_QUEUE_CAPACITY; ++i) {
        char name[8];
        snprintf(name, sizeof(name), "n%d", i);
        audio_queue_item_t it = item(APP_AUDIO_PRIORITY_NORMAL, name);
        check(audio_queue_push(&q, &it, NULL), "fill queue");
    }
    check(audio_queue_is_full(&q), "queue full");
    audio_queue_item_t extra = item(APP_AUDIO_PRIORITY_IMPORTANT, "extra");
    check(!audio_queue_push(&q, &extra, NULL), "non-Critical dropped when full");
    check(audio_queue_len(&q) == AUDIO_QUEUE_CAPACITY, "len unchanged");
    char out[32];
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "n0") == 0, "n0 still at head");
}

/* Queue full: Critical evicts the oldest non-Critical and sits at the head;
 * survivors keep their relative order. */
static void test_full_critical_evicts_oldest_noncritical(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    audio_queue_item_t a = item(APP_AUDIO_PRIORITY_NORMAL, "a");
    audio_queue_item_t b = item(APP_AUDIO_PRIORITY_IMPORTANT, "b");
    audio_queue_item_t c = item(APP_AUDIO_PRIORITY_NORMAL, "c");
    audio_queue_item_t d = item(APP_AUDIO_PRIORITY_NORMAL, "d");
    check(audio_queue_push(&q, &a, NULL), "push a");
    check(audio_queue_push(&q, &b, NULL), "push b");
    check(audio_queue_push(&q, &c, NULL), "push c");
    check(audio_queue_push(&q, &d, NULL), "push d");

    audio_queue_item_t evicted;
    memset(&evicted, 0, sizeof(evicted));
    audio_queue_item_t crit = item(APP_AUDIO_PRIORITY_CRITICAL, "crit");
    check(audio_queue_push(&q, &crit, &evicted), "Critical accepted on full queue");
    check(strcmp(evicted.phrase, "a") == 0, "oldest non-Critical 'a' evicted");
    check(evicted.priority == APP_AUDIO_PRIORITY_NORMAL, "evicted keeps its rank");
    check(audio_queue_len(&q) == AUDIO_QUEUE_CAPACITY, "len stays full");

    char out[32];
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "crit") == 0, "Critical at head");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "b") == 0, "survivor b");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "c") == 0, "survivor c");
    check(pop_phrase(&q, out, sizeof(out)) && strcmp(out, "d") == 0, "survivor d");
}

/* Queue full of Critical slots: an incoming Critical is dropped (nothing of
 * lower urgency left to evict). */
static void test_full_all_critical_drops_incoming(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    for (int i = 0; i < AUDIO_QUEUE_CAPACITY; ++i) {
        char name[8];
        snprintf(name, sizeof(name), "c%d", i);
        audio_queue_item_t it = item(APP_AUDIO_PRIORITY_CRITICAL, name);
        check(audio_queue_push(&q, &it, NULL), "fill Critical");
    }
    audio_queue_item_t extra = item(APP_AUDIO_PRIORITY_CRITICAL, "extra");
    check(!audio_queue_push(&q, &extra, NULL), "incoming Critical dropped");
    check(audio_queue_len(&q) == AUDIO_QUEUE_CAPACITY, "len unchanged");
}

/* drain returns every buffered item in order and empties the queue. */
static void test_drain(void)
{
    audio_queue_t q;
    audio_queue_init(&q);
    audio_queue_item_t a = item(APP_AUDIO_PRIORITY_NORMAL, "a");
    audio_queue_item_t b = item(APP_AUDIO_PRIORITY_IMPORTANT, "b");
    check(audio_queue_push(&q, &a, NULL), "push a");
    check(audio_queue_push(&q, &b, NULL), "push b");
    audio_queue_item_t out[AUDIO_QUEUE_CAPACITY];
    size_t n = audio_queue_drain(&q, out, AUDIO_QUEUE_CAPACITY);
    check(n == 2, "drain count == 2");
    check(strcmp(out[0].phrase, "a") == 0 && strcmp(out[1].phrase, "b") == 0,
          "drain keeps queue order");
    check(audio_queue_len(&q) == 0, "drain empties queue");
    check(audio_queue_drain(&q, out, AUDIO_QUEUE_CAPACITY) == 0,
          "drain on empty returns 0");
}

int main(void)
{
    printf("audio_queue host tests\n");
    test_priority_order();
    test_phrase_priority_mapping();
    test_important_preempts_normal();
    test_fifo_same_priority();
    test_pop_highest_priority();
    test_full_drops_non_critical();
    test_full_critical_evicts_oldest_noncritical();
    test_full_all_critical_drops_incoming();
    test_drain();
    if (failures == 0) {
        printf("PASS: all audio_queue tests\n");
        return 0;
    }
    printf("%d failure(s)\n", failures);
    return 1;
}
