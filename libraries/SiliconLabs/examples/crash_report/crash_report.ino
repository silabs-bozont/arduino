/*
   Crash report

   This sketch crashes on purpose to show the crash report the core prints on Serial
   before it resets the device.

   Open the Serial Monitor and send one of these characters:
    - 'm' - write to an invalid memory address
    - 'f' - call a function through an invalid pointer
    - 's' - overflow the stack with endless recursion

   The addresses in the 'Backtrace' line of the report are turned into function names and
   source lines with the 'addr2line' tool of the compiler, see the readme of the core.

   The report can be turned off under 'Tools > Crash report'.

   Compatible with all Silicon Labs Arduino boards.

   Author: Tamas Jozsi (Silicon Labs)
 */

void write_to_invalid_address();
void call_invalid_function();
uint32_t recurse_forever(uint32_t depth);

// Optional: adds a line to the end of the crash report.
// It runs in the fault handler - Serial and delay() cannot be used here.
void crash_report_user_hook()
{
  crash_report_print("Sketch   : crash report example\r\n");
}

void setup()
{
  Serial.begin(115200);
  Serial.println("Crash report example");
  Serial.println("Send 'm' (invalid memory access), 'f' (invalid function pointer) or 's' (stack overflow)");
}

void loop()
{
  if (!Serial.available()) {
    return;
  }

  switch (Serial.read()) {
    case 'm':
      Serial.println("Writing to an invalid memory address...");
      delay(10);
      write_to_invalid_address();
      break;
    case 'f':
      Serial.println("Calling a function through an invalid pointer...");
      delay(10);
      call_invalid_function();
      break;
    case 's':
      Serial.println("Overflowing the stack...");
      delay(10);
      Serial.println(recurse_forever(0));
      break;
    default:
      break;
  }
}

void write_to_invalid_address()
{
  // Volatile, so that the compiler does not know the address is invalid
  volatile uintptr_t address = 0x00000004;
  *reinterpret_cast<volatile uint32_t*>(address) = 42u;
}

void call_invalid_function()
{
  volatile uintptr_t address = 0x00000000;
  void (*function)() = reinterpret_cast<void (*)()>(address);
  function();
}

uint32_t recurse_forever(uint32_t depth)
{
  // Never reached in practice, the stack runs out long before
  volatile uint32_t max_depth = UINT32_MAX;
  if (depth == max_depth) {
    return 0u;
  }
  // The buffer makes every call use a noticeable amount of stack
  volatile uint8_t buffer[64];
  buffer[0] = static_cast<uint8_t>(depth);
  return recurse_forever(depth + 1u) + buffer[0];
}
