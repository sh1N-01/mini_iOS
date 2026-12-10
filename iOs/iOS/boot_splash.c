#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <conio.h>
/* ------------------------------------------------------------------ */
/*  Boot Splash Animation                                              */
/* ------------------------------------------------------------------ */
void boot_splash(int n)
{
    const int width = 24;
    int step, i;

    if(n == 1)
    {
        system("cls");
        printf("\nLoading Isiah's Operating System (iOS)\n\n");

        for (step = 0; step <= width; step++) 
        {
            int pct = (step * 100) / width;
            printf("\r  [");
            for (i = 0; i < width; i++) 
            {
                putchar(i < step ? '#' : '.');
            }
            printf("] %3d%%", pct);
            Sleep(60);
        }

        Sleep(250);
        printf("\n\nWelcome to iOS!\n");
        Sleep(1000);
        system("cls");
    }
    
    else
    {
        system("cls");
        printf("\nShutting off iOS...\n\n");

        for (step = 0; step <= width; step++) 
        {
            int pct = (step * 100) / width;
            printf("\r  [");
            for (i = 0; i < width; i++) 
            {
                putchar(i < step ? '#' : '.');
            }
            printf("] %3d%%", pct);
            Sleep(60);
        }
        printf("\n\nSession Terminated. Isiah is looking forward to seeing you again!\n");
    }
}