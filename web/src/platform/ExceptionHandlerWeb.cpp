// No signal/SEH based crash handling in WebAssembly; traps surface as JS exceptions.
#include "Common/ExceptionHandler/ExceptionHandler.h"
void ExceptionHandler_Init() {}
