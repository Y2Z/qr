# Program version
VERSION = 2.0.0

# Program name
PROG = qr

# Customize below to fit your system

# Paths
PREFIX ?= /usr/local
MANDIR ?= $(PREFIX)/share/man

# Libs
LIBS = -lz

# Optimization / user flags (may be overridden without breaking the build)
CFLAGS ?= -O3

# Required dialect, warning, and feature-test flags
QR_CFLAGS = -std=c99 -pedantic -Wall -Wextra -Wfatal-errors -pedantic-errors -D_XOPEN_SOURCE=500 -D_POSIX_C_SOURCE=200809L

# Compiler
CC ?= cc
