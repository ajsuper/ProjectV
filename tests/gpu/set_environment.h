// Sets a variable of this process's environment, over whatever it was: setenv is POSIX's, _putenv_s Windows'.
#pragma once

#include <cstdlib>

inline void setEnvironment(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}
