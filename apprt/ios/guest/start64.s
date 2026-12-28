// Minimal crt1 for arm64 iOS 7+: dyld jumps here with sp -> argc.
.text
.p2align 2
.globl start
start:
  bl _main
  bl _exit
