// A waiting line for a game's background reads (see read_queue.cpp).
#pragma once
#include <coreinit/filesystem.h>
#include <coreinit/filesystem_fsa.h>

typedef FSStatus (*ReadGenericFn)(FSClient *, FSCmdBlock *, uint8_t *, uint32_t size, uint32_t count, uint32_t pos, FSFileHandle, FSAReadFlag,
                                  FSErrorFlag, FSAsyncData *);

void readQueueInit(ReadGenericFn read);
void readQueueStop(); // the game is exiting: nothing more is started
FSStatus readQueueRead(FSClient *client, FSCmdBlock *block, uint8_t *buffer, uint32_t size, uint32_t count, uint32_t pos, FSFileHandle handle,
                       FSAReadFlag flag, FSErrorFlag errorMask, FSAsyncData *asyncData);
void readQueueBefore(FSFileHandle handle);                 // another call on this file: the reads before it go first
void readQueueCancel(FSClient *client, FSCmdBlock *block); // block null: all of the client's
void readQueueStats(uint32_t *reads, uint32_t *longest, uint32_t *cancelCalls, uint32_t *cancelled);

// exit_guard.cpp: completes a request the way coreinit does
FSStatus usbldrCompleteRequest(FSClient *client, FSCmdBlock *block, FSAsyncData *asyncData, FSStatus status);
