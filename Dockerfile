# OSuperBeauty official build environment.
# Uses the exact grader image/toolchain from the contest platform:
#   RISC-V: riscv64-linux-gnu-gcc 13.3.0, QEMU 10.0.2
#   LoongArch: loongarch64-linux-gnu-gcc 13.2.0, QEMU 10.0.2
FROM zhouzhouyi/os-contest:20260510

WORKDIR /src
COPY . /src

# Build both kernels from source to verify the toolchain and source tree.
RUN make all -j12

CMD ["make", "all", "-j12"]
