# Docker images used by tools/3ds. Sourced by the other scripts.
# Override either one from the environment to pin a version, e.g.
#   T3DS_AZAHAR_IMAGE=linuxserver/azahar:latest
# The Azahar image is pinned: 2127.1-ls54 (December 2026) and later have no
# Xvfb, openbox or ffmpeg and start Azahar another way, so run.sh can't use them.
: "${T3DS_DKP_IMAGE:=devkitpro/devkitarm:latest}"
: "${T3DS_AZAHAR_IMAGE:=linuxserver/azahar:12127.0-2-ls53}"
