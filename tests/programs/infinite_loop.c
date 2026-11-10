/* Busy loop forever: tests the -time limit (RLIMIT_CPU and wall-clock). */
int main(void)
{
    volatile unsigned long x = 0;
    for (;;)
        x++;
}
