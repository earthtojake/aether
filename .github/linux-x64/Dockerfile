# Build environment for aether on Linux x64.
#
# Matches the environment of official Blender 5.2 Linux builds: Rocky Linux 8, GCC 14 from
# gcc-toolset-14, CUDA 12.9 for the CUDA and OptiX kernels, CUDA 11.4 for the compute_75 PTX kernel,
# and the system GCC 8.5 as the CUDA host compiler.

FROM rockylinux/rockylinux:8.10

RUN dnf -y install 'dnf-command(config-manager)' && \
    dnf config-manager --set-enabled powertools && \
    dnf -y install epel-release && \
    dnf -y install gcc-toolset-14 cmake ninja-build git git-lfs patchelf make tar xz bzip2 python3 \
        ccache findutils binutils which \
        mesa-libEGL-devel mesa-libGL-devel mesa-libGLU-devel libxkbcommon-devel libX11-devel \
        libXcursor-devel libXi-devel libXinerama-devel libXrandr-devel libXt-devel libXxf86vm-devel \
        alsa-lib-devel pulseaudio-libs-devel jack-audio-connection-kit-devel dbus-devel && \
    dnf config-manager --add-repo \
        https://developer.download.nvidia.com/compute/cuda/repos/rhel8/x86_64/cuda-rhel8.repo && \
    dnf -y install \
        cuda-nvcc-12-9-12.9.86-1 cuda-cudart-devel-12-9-12.9.79-1 \
        cuda-nvcc-11-4-11.4.100-1 cuda-cudart-devel-11-4-11.4.108-1 && \
    dnf -y install gcc gcc-c++ && \
    dnf clean all

ENV PATH=/opt/rh/gcc-toolset-14/root/usr/bin:/usr/local/cuda-12.9/bin:$PATH \
    LD_LIBRARY_PATH=/opt/rh/gcc-toolset-14/root/usr/lib64
