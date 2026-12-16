FROM ghcr.io/wiiu-env/devkitppc:20260504

COPY --from=ghcr.io/wiiu-env/wiiumodulesystem:20260418-2f0b030 /artifacts $DEVKITPRO
COPY --from=ghcr.io/wiiu-env/wiiupluginsystem:20260503-0e26d9f /artifacts $DEVKITPRO
COPY --from=ghcr.io/wiiu-env/libmocha:20260331-50fefdf /artifacts $DEVKITPRO
COPY --from=ghcr.io/wiiu-env/libcontentredirection:20260418-cb414b0 /artifacts $DEVKITPRO

WORKDIR /project
