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

#include "Arduino.h"
#include "crash_report.h"
#include "arduino_serial_config.h"

// The core owns these symbols in every protocol stack variant:
//   HardFault_Handler, BusFault_Handler, UsageFault_Handler  - CPU fault vectors
//   mpu_fault_handler             - called by the MemManage_Handler of the SDK
//   vApplicationStackOverflowHook - called by FreeRTOS when a task overflows its stack
//
// The Matter and Zigbee SDKs have their own versions of them. Those are renamed to
// 'arduino_sdk_<name>' when the variant is generated (see package/generate_gsdk.py).
// With the crash report disabled the core only forwards to the renamed SDK version
// if there is one, otherwise it does what the SDK default did.

extern "C" {
// Limits of the main stack (used by interrupt handlers) and end of the code in flash, from the linker script
extern uint32_t __StackLimit;
extern uint32_t __StackTop;
extern uint32_t __etext;
}

#ifndef ARDUINO_SILABS_CRASH_REPORT_DISABLED

// Vector identifiers passed by the entry stubs below
static const uint32_t VECTOR_HARD_FAULT = 0u;
static const uint32_t VECTOR_BUS_FAULT = 1u;
static const uint32_t VECTOR_USAGE_FAULT = 2u;
static const uint32_t VECTOR_MPU_FAULT = 3u;

// Upper bound for waiting on the UART, around 10 ms per character
static const uint32_t TX_SPIN_LIMIT = 100000u;
// Stack words searched for return addresses above the stack pointer
static const uint32_t BACKTRACE_SCAN_WORDS = 256u;
// Addresses printed in the backtrace, including PC and LR
static const uint32_t BACKTRACE_MAX_ADDRESSES = 12u;
// Words stacked by the CPU on exception entry: r0-r3, r12, lr, pc, xpsr
static const uint32_t FRAME_WORDS = 8u;
// Additional words stacked when the interrupted code used the FPU: s0-s15, fpscr, reserved
static const uint32_t FRAME_FPU_WORDS = 18u;

static volatile bool output_ready = false;
static TaskHandle_t arduino_task = nullptr;
static volatile bool report_in_progress = false;

// -----------------------------------------------------------------------------
// Entry stubs
//
// Written in assembly so that the registers are captured before any compiler generated
// code touches them. Each stub passes its identifier, both stack pointers and the
// exception return code to crash_report_fault_handler(), which does not return.
// If the main stack pointer is outside the main stack then it is moved back to the top
// first, otherwise the handler itself would fault.
__asm__ (
  ".syntax unified\n"
  ".thumb\n"
  ".section .text.crash_report_entry,\"ax\",%progbits\n"

  ".global HardFault_Handler\n"
  ".type HardFault_Handler,%function\n"
  ".thumb_func\n"
  "HardFault_Handler:\n"
  "  movs r0, #0\n"
  "  b crash_report_fault_entry\n"

  ".global BusFault_Handler\n"
  ".type BusFault_Handler,%function\n"
  ".thumb_func\n"
  "BusFault_Handler:\n"
  "  movs r0, #1\n"
  "  b crash_report_fault_entry\n"

  ".global UsageFault_Handler\n"
  ".type UsageFault_Handler,%function\n"
  ".thumb_func\n"
  "UsageFault_Handler:\n"
  "  movs r0, #2\n"
  "  b crash_report_fault_entry\n"

  ".global mpu_fault_handler\n"
  ".type mpu_fault_handler,%function\n"
  ".thumb_func\n"
  "mpu_fault_handler:\n"
  "  movs r0, #3\n"

  ".type crash_report_fault_entry,%function\n"
  ".thumb_func\n"
  "crash_report_fault_entry:\n"
  "  cpsid i\n"
  "  mrs r1, msp\n"
  "  mrs r2, psp\n"
  "  mov r3, lr\n"
  "  ldr r4, =__StackLimit\n"
  "  add r4, r4, #256\n"
  "  cmp sp, r4\n"
  "  blo 1f\n"
  "  ldr r4, =__StackTop\n"
  "  cmp sp, r4\n"
  "  bls 2f\n"
  "1:\n"
  "  ldr r4, =__StackTop\n"
  "  msr msp, r4\n"
  "2:\n"
  "  b.w crash_report_fault_handler\n"
  ".ltorg\n"
  ".text\n"
  );

// -----------------------------------------------------------------------------
// Polled output to the Serial UART, usable from any context

__attribute__((unused)) static void put_char(EUSART_TypeDef* uart, char c)
{
  for (uint32_t i = 0u; i < TX_SPIN_LIMIT && (uart->STATUS & EUSART_STATUS_TXFL) == 0u; i++) {
  }
  uart->TXDATA = static_cast<uint32_t>(static_cast<uint8_t>(c));
}

__attribute__((unused)) static void put_char(USART_TypeDef* uart, char c)
{
  for (uint32_t i = 0u; i < TX_SPIN_LIMIT && (uart->STATUS & USART_STATUS_TXBL) == 0u; i++) {
  }
  uart->TXDATA = static_cast<uint32_t>(static_cast<uint8_t>(c));
}

__attribute__((unused)) static void wait_tx_idle(EUSART_TypeDef* uart)
{
  for (uint32_t i = 0u; i < TX_SPIN_LIMIT && (uart->STATUS & EUSART_STATUS_TXIDLE) == 0u; i++) {
  }
}

__attribute__((unused)) static void wait_tx_idle(USART_TypeDef* uart)
{
  for (uint32_t i = 0u; i < TX_SPIN_LIMIT && (uart->STATUS & USART_STATUS_TXIDLE) == 0u; i++) {
  }
}

void crash_report_print(const char* str)
{
  if (!output_ready || str == nullptr) {
    return;
  }
  while (*str != '\0') {
    put_char(SL_SERIAL_PERIPHERAL, *str++);
  }
}

void crash_report_print_hex(uint32_t value)
{
  static const char digits[] = "0123456789abcdef";
  char text[11];
  text[0] = '0';
  text[1] = 'x';
  for (uint32_t i = 0u; i < 8u; i++) {
    text[2u + i] = digits[(value >> (28u - 4u * i)) & 0xfu];
  }
  text[10] = '\0';
  crash_report_print(text);
}

static void print_dec(uint32_t value)
{
  char text[11];
  size_t pos = sizeof(text);
  text[--pos] = '\0';
  do {
    text[--pos] = static_cast<char>('0' + (value % 10u));
    value /= 10u;
  } while (value != 0u);
  crash_report_print(&text[pos]);
}

static void print_labeled_hex(const char* label, uint32_t value)
{
  crash_report_print(label);
  crash_report_print_hex(value);
}

void crash_report_set_output_ready(bool ready)
{
  output_ready = ready;
}

void crash_report_init(void)
{
  arduino_task = xTaskGetCurrentTaskHandle();
}

// -----------------------------------------------------------------------------
// Helpers for reading memory which may be corrupt

static bool is_ram_range(const void* ptr, size_t size)
{
  const uintptr_t addr = reinterpret_cast<uintptr_t>(ptr);
  return addr >= SRAM_BASE && addr <= (SRAM_BASE + SRAM_SIZE - size);
}

static bool is_ram_word(const uint32_t* ptr)
{
  return (reinterpret_cast<uintptr_t>(ptr) & 3u) == 0u && is_ram_range(ptr, sizeof(uint32_t));
}

static bool is_code_address(uint32_t value)
{
  const uint32_t addr = value & ~1u;
  return addr >= FLASH_BASE + 4u && addr < reinterpret_cast<uint32_t>(&__etext);
}

// True when the value looks like a return address: it points into the code in flash
// and the instruction before it is a function call.
static bool is_return_address(uint32_t value)
{
  if ((value & 1u) == 0u || !is_code_address(value)) {
    return false;
  }
  const uint16_t* instr = reinterpret_cast<const uint16_t*>(value & ~1u);
  // BL <label>
  if ((instr[-2] & 0xf800u) == 0xf000u && (instr[-1] & 0xd000u) == 0xd000u) {
    return true;
  }
  // BLX <register>
  return (instr[-1] & 0xff87u) == 0x4780u;
}

// Prints the name of a task, leaving out anything which is not a printable character
static void print_task_name(const char* name)
{
  if (!is_ram_range(name, configMAX_TASK_NAME_LEN)) {
    crash_report_print("?");
    return;
  }
  char text[configMAX_TASK_NAME_LEN + 1];
  size_t len = 0u;
  for (; len < configMAX_TASK_NAME_LEN && name[len] != '\0'; len++) {
    text[len] = (name[len] >= ' ' && name[len] <= '~') ? name[len] : '?';
  }
  text[len] = '\0';
  crash_report_print(text);
}

// -----------------------------------------------------------------------------
// Report sections

static void print_header()
{
  crash_report_print("\r\n\r\n========== CRASH REPORT ==========\r\n");
}

// Prints the uptime, the user lines and the footer, then resets the device
__attribute__((noreturn)) static void finish_and_reset(bool has_backtrace)
{
  crash_report_print("Uptime   : ");
  print_dec(millis());
  crash_report_print(" ms\r\n");
  if (has_backtrace) {
    crash_report_print("Decode   : arm-none-eabi-addr2line -pfiaC -e <sketch>.elf <backtrace addresses>\r\n");
  }
  crash_report_user_hook();
  crash_report_print("Resetting the device...\r\n==================================\r\n");
  if (output_ready) {
    wait_tx_idle(SL_SERIAL_PERIPHERAL);
  }
  NVIC_SystemReset();
  for (;;) {
  }
}

// Prints one line telling what went wrong, based on the fault status registers
static void print_cause(uint32_t vector, uint32_t cfsr, uint32_t hfsr, uint32_t mmfar, uint32_t bfar)
{
  crash_report_print("Cause    : ");
  if ((cfsr & SCB_CFSR_DIVBYZERO_Msk) != 0u) {
    crash_report_print("Divide by zero");
  } else if ((cfsr & SCB_CFSR_UNDEFINSTR_Msk) != 0u) {
    crash_report_print("Undefined instruction");
  } else if ((cfsr & SCB_CFSR_INVSTATE_Msk) != 0u) {
    crash_report_print("Invalid execution state (call through a bad function pointer?)");
  } else if ((cfsr & SCB_CFSR_INVPC_Msk) != 0u) {
    crash_report_print("Invalid return from an interrupt handler");
  } else if ((cfsr & SCB_CFSR_NOCP_Msk) != 0u) {
    crash_report_print("Floating point unit used while it is not enabled");
  } else if ((cfsr & SCB_CFSR_UNALIGNED_Msk) != 0u) {
    crash_report_print("Unaligned memory access");
  } else if ((cfsr & SCB_CFSR_STKOF_Msk) != 0u) {
    crash_report_print("Stack overflow (stack limit reached)");
  } else if ((cfsr & (SCB_CFSR_STKERR_Msk | SCB_CFSR_MSTKERR_Msk)) != 0u) {
    crash_report_print("Stack pointer is invalid (stack overflow or memory corruption?)");
  } else if ((cfsr & (SCB_CFSR_UNSTKERR_Msk | SCB_CFSR_MUNSTKERR_Msk)) != 0u) {
    crash_report_print("Stack is corrupt on return from an interrupt handler");
  } else if ((cfsr & SCB_CFSR_IBUSERR_Msk) != 0u) {
    crash_report_print("Code executed from an invalid address");
  } else if ((cfsr & SCB_CFSR_IACCVIOL_Msk) != 0u) {
    crash_report_print("Code executed from a protected memory region");
  } else if ((cfsr & (SCB_CFSR_PRECISERR_Msk | SCB_CFSR_DACCVIOL_Msk)) != 0u) {
    const bool is_bus = (cfsr & SCB_CFSR_PRECISERR_Msk) != 0u;
    crash_report_print(is_bus ? "Invalid memory access" : "Access to a protected memory region");
    const bool address_valid = (cfsr & (is_bus ? SCB_CFSR_BFARVALID_Msk : SCB_CFSR_MMARVALID_Msk)) != 0u;
    if (address_valid) {
      const uint32_t address = is_bus ? bfar : mmfar;
      print_labeled_hex(" at ", address);
      if (address < 0x1000u) {
        crash_report_print(" (null pointer?)");
      }
    }
  } else if ((cfsr & SCB_CFSR_IMPRECISERR_Msk) != 0u) {
    crash_report_print("Invalid memory access (address not known)");
  } else if ((cfsr & (SCB_CFSR_LSPERR_Msk | SCB_CFSR_MLSPERR_Msk)) != 0u) {
    crash_report_print("Fault while saving the floating point registers");
  } else if ((hfsr & SCB_HFSR_VECTTBL_Msk) != 0u) {
    crash_report_print("Interrupt vector could not be read");
  } else if ((hfsr & SCB_HFSR_DEBUGEVT_Msk) != 0u) {
    crash_report_print("Breakpoint instruction without a debugger");
  } else {
    crash_report_print("Unknown fault");
  }

  switch (vector) {
    case VECTOR_BUS_FAULT:
      crash_report_print(" [BusFault]\r\n");
      break;
    case VECTOR_USAGE_FAULT:
      crash_report_print(" [UsageFault]\r\n");
      break;
    case VECTOR_MPU_FAULT:
      crash_report_print(" [MemManage]\r\n");
      break;
    case VECTOR_HARD_FAULT:
    default:
      crash_report_print(" [HardFault]\r\n");
      break;
  }
}

// Prints whether a task or an interrupt handler was running, based on the exception
// number in the program status register of the interrupted code
static void print_context(bool psr_valid, uint32_t psr)
{
  crash_report_print("Context  : ");
  const uint32_t exception = psr & xPSR_ISR_Msk;
  if (psr_valid && exception != 0u) {
    crash_report_print("interrupt handler, exception ");
    print_dec(exception);
    if (exception >= 16u) {
      crash_report_print(" (IRQ ");
      print_dec(exception - 16u);
      crash_report_print(")");
    }
    crash_report_print("\r\n");
    return;
  }
  if (!psr_valid && (SCB->ICSR & SCB_ICSR_RETTOBASE_Msk) == 0u) {
    crash_report_print("interrupt handler\r\n");
    return;
  }
  if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
    crash_report_print("startup, before the tasks run\r\n");
    return;
  }
  const TaskHandle_t task = xTaskGetCurrentTaskHandle();
  if (task != nullptr && task == arduino_task) {
    crash_report_print("Arduino task (setup/loop)\r\n");
    return;
  }
  crash_report_print("task \"");
  // The task control block is checked before it is read, it may be corrupt
  if (is_ram_range(task, sizeof(StaticTask_t))) {
    print_task_name(pcTaskGetName(task));
  } else {
    crash_report_print("?");
  }
  crash_report_print("\"\r\n");
}

// Prints PC and LR, then the return addresses found on the stack from 'from' upwards.
// The first addresses are the innermost calls. Addresses left over from earlier calls
// or from beyond the end of the stack can show up towards the end of the list.
static void print_backtrace(bool frame_valid, uint32_t pc, uint32_t lr, const uint32_t* from, const uint32_t* stack_end)
{
  uint32_t count = 0u;
  crash_report_print("Backtrace:");
  if (frame_valid && is_code_address(pc)) {
    print_labeled_hex(" ", pc & ~1u);
    count++;
  }
  if (frame_valid && is_return_address(lr)) {
    print_labeled_hex(" ", lr & ~1u);
    count++;
  }

  const uint32_t* to = from + BACKTRACE_SCAN_WORDS;
  if (stack_end != nullptr && stack_end > from && stack_end < to) {
    to = stack_end;
  }
  for (const uint32_t* ptr = from; ptr < to && is_ram_word(ptr) && count < BACKTRACE_MAX_ADDRESSES; ptr++) {
    if (is_return_address(*ptr)) {
      print_labeled_hex(" ", *ptr & ~1u);
      count++;
    }
  }
  if (count == 0u) {
    crash_report_print(" not available");
  }
  crash_report_print("\r\n");
}

// Returns the end of the stack of the running task if FreeRTOS records it, otherwise nullptr
static const uint32_t* current_task_stack_end()
{
  #if (configRECORD_STACK_HIGH_ADDRESS == 1)
  if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
    return nullptr;
  }
  const TaskHandle_t task = xTaskGetCurrentTaskHandle();
  if (!is_ram_range(task, sizeof(StaticTask_t))) {
    return nullptr;
  }
  TaskStatus_t status;
  // Only reads the task control block: no stack high water mark, state given
  vTaskGetInfo(task, &status, pdFALSE, eRunning);
  return reinterpret_cast<const uint32_t*>(status.pxEndOfStack) + 1;
  #else
  return nullptr;
  #endif
}

// -----------------------------------------------------------------------------
// Fault handler, called by the entry stubs with interrupts disabled

extern "C" __attribute__((used, noreturn)) void crash_report_fault_handler(uint32_t vector,
                                                                           const uint32_t* msp,
                                                                           const uint32_t* psp,
                                                                           uint32_t exc_return)
{
  // A fault in this handler ends up here again: do not try to print a second time
  if (report_in_progress) {
    NVIC_SystemReset();
  }
  report_in_progress = true;

  const uint32_t cfsr = SCB->CFSR;
  const uint32_t hfsr = SCB->HFSR;
  const uint32_t mmfar = SCB->MMFAR;
  const uint32_t bfar = SCB->BFAR;

  // The MemManage_Handler of the SDK calls mpu_fault_handler as a normal function, after
  // pushing a register and its own LR (the exception return code) on the main stack.
  // Take the code from there if that is what the top of the stack looks like.
  if (vector == VECTOR_MPU_FAULT
      && (exc_return & 0xff000000u) != 0xff000000u
      && is_ram_word(msp)
      && is_ram_word(msp + 1)
      && (msp[1] & 0xff000000u) == 0xff000000u) {
    exc_return = msp[1];
    msp += 2;
  }

  // Find the registers the CPU stacked when the fault happened. The exception return code
  // tells which stack was in use. Without it the frame is only known if a task was interrupted.
  const uint32_t* frame = nullptr;
  bool on_main_stack = false;
  bool fpu_frame = false;
  if ((exc_return & 0xff000000u) == 0xff000000u) {
    on_main_stack = (exc_return & 0x4u) == 0u;
    fpu_frame = (exc_return & 0x10u) == 0u;
    frame = on_main_stack ? msp : psp;
  } else if ((SCB->ICSR & SCB_ICSR_RETTOBASE_Msk) != 0u) {
    frame = psp;
  }
  // The frame holds no registers if the CPU could not write it
  const bool stacking_failed = (cfsr & (SCB_CFSR_STKERR_Msk | SCB_CFSR_MSTKERR_Msk | SCB_CFSR_STKOF_Msk)) != 0u;
  const bool frame_valid = frame != nullptr
                           && !stacking_failed
                           && is_ram_word(frame)
                           && is_ram_word(frame + FRAME_WORDS - 1u);

  print_header();
  print_cause(vector, cfsr, hfsr, mmfar, bfar);
  print_context(frame_valid, frame_valid ? frame[7] : 0u);

  if (frame_valid) {
    print_labeled_hex("Registers: PC ", frame[6]);
    print_labeled_hex(" LR ", frame[5]);
    print_labeled_hex(" SP ", reinterpret_cast<uint32_t>(frame + FRAME_WORDS + (fpu_frame ? FRAME_FPU_WORDS : 0u)));
    print_labeled_hex(" xPSR ", frame[7]);
    print_labeled_hex("\r\n           R0 ", frame[0]);
    print_labeled_hex(" R1 ", frame[1]);
    print_labeled_hex(" R2 ", frame[2]);
    print_labeled_hex(" R3 ", frame[3]);
    print_labeled_hex(" R12 ", frame[4]);
    crash_report_print("\r\n");
  } else {
    crash_report_print("Registers: not available, the stack pointer was invalid\r\n");
  }
  print_labeled_hex("Status   : CFSR ", cfsr);
  print_labeled_hex(" HFSR ", hfsr);
  print_labeled_hex(" MMFAR ", mmfar);
  print_labeled_hex(" BFAR ", bfar);
  crash_report_print("\r\n");

  if (frame_valid) {
    const uint32_t* stack_end = on_main_stack ? &__StackTop : current_task_stack_end();
    print_backtrace(true, frame[6], frame[5], frame + FRAME_WORDS, stack_end);
  } else {
    print_backtrace(false, 0u, 0u, nullptr, nullptr);
  }

  finish_and_reset(frame_valid);
}

// -----------------------------------------------------------------------------
// FreeRTOS stack overflow hook. Called from the context switch when the stack pointer
// of the task switched out is beyond its stack or the end of its stack was overwritten.

extern "C" void vApplicationStackOverflowHook(TaskHandle_t task, char* task_name)
{
  __disable_irq();
  if (report_in_progress) {
    NVIC_SystemReset();
  }
  report_in_progress = true;

  print_header();
  if (task != nullptr && task == arduino_task) {
    crash_report_print("Cause    : Stack overflow in the Arduino task (setup/loop)\r\n");
  } else {
    crash_report_print("Cause    : Stack overflow in task \"");
    print_task_name(task_name);
    crash_report_print("\"\r\n");
  }
  crash_report_print("Hint     : large local variables (arrays, buffers) and deep or endless recursion use up the stack\r\n");
  finish_and_reset(false);
}

SL_WEAK void crash_report_user_hook(void)
{
  ;
}

#else // ARDUINO_SILABS_CRASH_REPORT_DISABLED

// -----------------------------------------------------------------------------
// Crash report disabled: forward to the handlers of the SDK, renamed to
// 'arduino_sdk_<name>' in the Matter and Zigbee variants. A branch to a weak symbol
// which is not defined continues with the next instruction, which is what the SDK
// does without a handler of its own: halt on faults, reset on a memory protection fault.

extern "C" __attribute__((used, noreturn)) void crash_report_system_reset(void)
{
  NVIC_SystemReset();
  for (;;) {
  }
}

__asm__ (
  ".syntax unified\n"
  ".thumb\n"
  ".section .text.crash_report_entry,\"ax\",%progbits\n"
  ".weak arduino_sdk_HardFault_Handler\n"
  ".weak arduino_sdk_BusFault_Handler\n"
  ".weak arduino_sdk_UsageFault_Handler\n"
  ".weak arduino_sdk_mpu_fault_handler\n"

  ".global HardFault_Handler\n"
  ".type HardFault_Handler,%function\n"
  ".thumb_func\n"
  "HardFault_Handler:\n"
  "  b.w arduino_sdk_HardFault_Handler\n"
  "  b .\n"

  ".global BusFault_Handler\n"
  ".type BusFault_Handler,%function\n"
  ".thumb_func\n"
  "BusFault_Handler:\n"
  "  b.w arduino_sdk_BusFault_Handler\n"
  "  b .\n"

  ".global UsageFault_Handler\n"
  ".type UsageFault_Handler,%function\n"
  ".thumb_func\n"
  "UsageFault_Handler:\n"
  "  b.w arduino_sdk_UsageFault_Handler\n"
  "  b .\n"

  ".global mpu_fault_handler\n"
  ".type mpu_fault_handler,%function\n"
  ".thumb_func\n"
  "mpu_fault_handler:\n"
  "  b.w arduino_sdk_mpu_fault_handler\n"
  "  b.w crash_report_system_reset\n"
  ".text\n"
  );

extern "C" {
SL_WEAK void arduino_sdk_vApplicationStackOverflowHook(TaskHandle_t task, char* task_name);

void vApplicationStackOverflowHook(TaskHandle_t task, char* task_name)
{
  if (arduino_sdk_vApplicationStackOverflowHook != nullptr) {
    arduino_sdk_vApplicationStackOverflowHook(task, task_name);
  }
}
}

void crash_report_print(const char* str)
{
  (void)str;
}

void crash_report_print_hex(uint32_t value)
{
  (void)value;
}

void crash_report_set_output_ready(bool ready)
{
  (void)ready;
}

void crash_report_init(void)
{
  ;
}

#endif // ARDUINO_SILABS_CRASH_REPORT_DISABLED
