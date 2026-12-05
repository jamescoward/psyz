# Docker images used by tools/3ds. Sourced by the other scripts.
# Override either one from the environment to pin a version, e.g.
#   T3DS_AZAHAR_IMAGE=linuxserver/azahar:2127.0.2-ls55
: "${T3DS_DKP_IMAGE:=devkitpro/devkitarm:latest}"
: "${T3DS_AZAHAR_IMAGE:=linuxserver/azahar:latest}"
