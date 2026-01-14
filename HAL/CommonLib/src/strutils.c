#include "common_lib.h"
#include "strutils.h"
#include "cal_annotate.h"
#include "cal_warning.h"

ALWAYS_INLINE
void
swap(
    INOUT   BYTE* a,
    INOUT   BYTE* b
    )
{
    *a ^= *b;
    *b ^= *a;
    *a ^= *b;
}

void
itoa(
    IN      PVOID       valueAddress,
    IN      BOOLEAN     signedValue,
    OUT_Z   char*       buffer,
    IN      DWORD       base,
    IN      BOOLEAN     is64BitValue
    )
{
    DWORD index = 0;
    DWORD i;
    QWORD value;
    BOOLEAN negative;

    ASSERT( NULL != valueAddress );
    ASSERT( NULL != buffer );
    ASSERT( 0 != base );

    negative = FALSE;

    if (is64BitValue)
    {
        if (signedValue)
        {
            if (0 > *(INT64*)valueAddress)
            {
                negative = TRUE;
            }
        }

        if (negative)
        {
            value = (-(*(INT64*)valueAddress));
        }
        else
        {
            value = *(QWORD*)valueAddress;
        }
    }
    else
    {
        if (signedValue)
        {
            if (0 > *(INT32*)valueAddress)
            {
                negative = TRUE;
            }
        }

        if (negative)
        {
            value = (-(*(INT32*)valueAddress));
        }
        else
        {
            value = *(DWORD*)valueAddress;
        }
    }



    if (0 == value)
    {
        buffer[index] = '0';
        index++;
    }

    while (0 != value)
    {
        int digit = (value % base);
        if (digit > 9)
        {
            buffer[index] = (char)(digit - 10) + 'A';
        }
        else
        {
            buffer[index] = (char)digit + '0';
        }

        value = value / base;
        index++;
    }

    if (negative)
    {
        buffer[index] = '-';
        index++;
    }
    buffer[index] = '\0';

    for (i = 0; i < index / 2; ++i)
    {
        swap((BYTE*)&buffer[i], (BYTE*)&buffer[index - i - 1]);
    }
}

WARNING_PUSH
GNU_WARNING_IGNORE("-Wtautological-constant-out-of-range-compare")

void
atoi(
    _When_(!is64BitValue, OUT_WRITES_BYTES_ALL(sizeof(DWORD)))
    _When_(is64BitValue, OUT_WRITES_BYTES_ALL(sizeof(QWORD)))
            PVOID       valueAddress,
    IN_Z    char*       buffer,
    IN      DWORD       base,
    IN      BOOLEAN     is64BitValue
    )
{
    DWORD i;
    QWORD value;
    BOOLEAN negative;

    ASSERT( NULL != valueAddress );
    ASSERT( NULL != buffer );
    ASSERT( 0 != base );

    i = 0;
    value = 0;
    negative = FALSE;

    if ('-' == buffer[0])
    {
        negative = TRUE;
        i = 1;
    }

    for (; buffer[i] != '\0'; ++i)
    {
        char c;
        BYTE currentCharValue;

        ASSERT(isascii(buffer[i]));
        c = tolower(buffer[i]);

        if ('0' <= c && c <= '9')
        {
            currentCharValue = c - '0';
        }
        else if ('a' <= c && c <= 'z')
        {
            currentCharValue = c - 'a' + 10;
        }
        else
        {
            currentCharValue = MAX_BYTE;
        }

        if (currentCharValue >= base)
        {
            break;
        }

        value = value * base + currentCharValue;
    }

    value = negative ? - (INT64)value : value;

    if (is64BitValue)
    {
        *((PQWORD)valueAddress) = value;
    }
    else
    {
        ASSERT( negative || (value <= MAX_DWORD) );

        *((PDWORD)valueAddress) = (DWORD) value;
    }
}

WARNING_POP
