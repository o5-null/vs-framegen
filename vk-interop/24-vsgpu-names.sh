#!/usr/bin/env bash
set -u
echo "== GPU API entry names"
grep -oE '\b[a-zA-Z]*[Gg][Pp][Uu][a-zA-Z]*\b' /tmp/vsvk82.h | sort -u | head -50
echo
echo "== import/export function signatures"
grep -nE 'importGPU|exportGPU|setVulkanDevice|getVulkanCoreInfo|enumerateVulkanDevices' /tmp/vsvk82.h | head -20
