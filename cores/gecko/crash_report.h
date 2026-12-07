/*
 * This file is part of the Silicon Labs Arduino Core
 *
 * The MIT License (MIT)
 *
 * Copyright 2026 Silicon Laboratories Inc. www.silabs.com
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#ifndef CRASH_REPORT_H
#define CRASH_REPORT_H

// Crash report
//
// When the CPU hits a fault (invalid memory access, undefined instruction, divide by zero...)
// or the RTOS detects a task stack overflow, the core prints a short report on Serial
// and resets the device. Without it the device hangs or resets silently.
//
// The report is on by default. It is turned off with 'Tools > Crash report > Disabled',
// which defines ARDUINO_SILABS_CRASH_REPORT_DISABLED and brings back the fault handling
// of the SDK of the selected protocol stack.
//
// The report is only printed if Serial.begin() was called.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/***************************************************************************//**
 * Called at the end of the crash report, before the device resets.
 * Sketches can define it to add their own lines to the report or to put
 * outputs into a safe state.
 *
 * It runs in the fault handler with interrupts disabled: it must be short and
 * it cannot use Serial, delay() or any other function which blocks.
 * Use crash_report_print() and crash_report_print_hex() for output.
 ******************************************************************************/
void crash_report_user_hook(void);

/***************************************************************************//**
 * Prints a string on Serial with polled register writes.
 * For use in crash_report_user_hook().
 *
 * @param[in] str Null terminated string
 ******************************************************************************/
void crash_report_print(const char* str);

/***************************************************************************//**
 * Prints a number on Serial as "0x" and eight hex digits.
 * For use in crash_report_user_hook().
 *
 * @param[in] value The number to print
 ******************************************************************************/
void crash_report_print_hex(uint32_t value);

/***************************************************************************//**
 * Tells the crash report whether the Serial UART is set up.
 * Called by the core from Serial.begin() and Serial.end().
 *
 * @param[in] ready True when the UART can transmit
 ******************************************************************************/
void crash_report_set_output_ready(bool ready);

/***************************************************************************//**
 * Initializes the crash report. Called by the core at the start of main().
 *
 * It must be called from the task which runs setup() and loop(): the SDK creates
 * that task without a name, so the report recognizes it by the handle saved here.
 ******************************************************************************/
void crash_report_init(void);

#ifdef __cplusplus
}
#endif

#endif // CRASH_REPORT_H
