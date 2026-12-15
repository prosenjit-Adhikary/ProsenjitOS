#include <stdio.h>
#include "input.h"

int main(void)
{
    if (pros_input_selftest() != PROS_INPUT_OK) {
        fputs("native input decoder/queue tests failed\n", stderr);
        return 1;
    }
    puts("native input decoder/queue tests passed");
    return 0;
}
