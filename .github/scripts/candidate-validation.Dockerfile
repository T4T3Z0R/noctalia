FROM docker.io/archlinux/archlinux@sha256:b7a32ec7d45aec1ff470ab93f5f8d886de774e718a452957fbb99a457cc9178c

RUN chmod 700 /etc/pacman.d/gnupg \
    && pacman-key --init \
    && pacman-key --populate archlinux \
    && pacman -Syu --noconfirm --needed \
        base-devel git meson ninja pkgconf \
        wayland wayland-protocols \
        libglvnd freetype2 fontconfig noto-fonts \
        cairo pango harfbuzz \
        libxkbcommon glib2 \
        libsecret libsodium \
        sdbus-cpp libpipewire wireplumber polkit \
        pam curl libwebp libjxl libsndfile librsvg \
        libqalculate libxml2 \
        md4c tomlplusplus libical \
        nlohmann-json stb \
        jemalloc just clang clang22 \
    && pacman-key --populate archlinux \
    && pacman -Scc --noconfirm \
    && groupadd --gid 20000 builduser \
    && useradd --uid 20000 --gid 20000 \
        --create-home builduser \
    && install -d -m 700 \
        -o builduser -g builduser /source

ENV HOME=/home/builduser
ENV LANG=C.UTF-8

USER 20000:20000
WORKDIR /source

ENTRYPOINT ["/usr/bin/bash", "--noprofile", "--norc"]
