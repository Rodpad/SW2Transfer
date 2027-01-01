#pragma once

#include <switch.h>

#include "notify.h"

/* This homebrew's own notifications, kept until they end. */

/* As the notify* functions of the same names. Any thread can call them. */
NotifyId outboxShow(const Notification* notification);
bool outboxChange(NotifyId id, const Notification* notification);
NotifyState outboxGetState(NotifyId id);
void outboxClose(NotifyId id);
bool outboxSetDefaults(const Notification* defaults);

/* Gives notifications without an icon this one, of CARD_ICON_BYTES, or none if NULL.
 * Returns false without memory. Any thread can call it. */
bool outboxSetDefaultIcon(const u8* scaled_rgba);

/* The library's thread calls the functions below. */

/* Finds the leader ahead of the first notification, in an NRO, where it takes long. */
void outboxPrepare(void);

/* Call it when another program holds the display: it can be a leader that started after
 * the last search. */
void outboxDisplayBusy(void);

/* Tells the leader about each notification, sends the content that it asks for and
 * forgets those that ended. Finds a new leader when the current one exits. */
void outboxUpdate(void);

bool outboxIsEmpty(void);

/* Forgets all notifications. The leader keeps showing those already on screen. */
void outboxClear(void);
