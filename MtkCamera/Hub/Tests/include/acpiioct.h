/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef HUB_TEST_ACPIIOCT_H
#define HUB_TEST_ACPIIOCT_H
#include <ntddk.h>

#define IOCTL_ACPI_EVAL_METHOD 0x32c004u
#define ACPI_EVAL_INPUT_BUFFER_SIGNATURE 'BieA'
#define ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER_SIGNATURE 'IieA'
#define ACPI_EVAL_OUTPUT_BUFFER_SIGNATURE 'BoeA'
#define ACPI_METHOD_ARGUMENT_INTEGER 0
#define ACPI_METHOD_ARGUMENT_BUFFER 2
#define FIELD_OFFSET(Type, Field) offsetof(Type, Field)

typedef struct {
    ULONG Signature;
    UCHAR MethodName[4];
} ACPI_EVAL_INPUT_BUFFER;

typedef struct {
    ULONG Signature;
    UCHAR MethodName[4];
    ULONG IntegerArgument;
} ACPI_EVAL_INPUT_BUFFER_SIMPLE_INTEGER;

typedef struct {
    USHORT Type, DataLength;
    union {
        ULONG Argument;
        UCHAR Data[4];
    };
} ACPI_METHOD_ARGUMENT;

typedef struct {
    ULONG Signature, Length, Count;
    ACPI_METHOD_ARGUMENT Argument[1];
} ACPI_EVAL_OUTPUT_BUFFER;

#endif
