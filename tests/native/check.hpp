#pragma once
#include <cstdio>
#include <cstdlib>

#define CHECK(expr)                                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!(expr))                                                                                                   \
        {                                                                                                              \
            std::printf("CHECK FAILED %s:%d: %s\n", __FILE__, __LINE__, #expr);                                        \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)
