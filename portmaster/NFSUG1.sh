#!/bin/bash

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}

if [ -d "/opt/system/Tools/PortMaster/" ]; then
  controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then
  controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then
  controlfolder="$XDG_DATA_HOME/PortMaster"
else
  controlfolder="/roms/ports/PortMaster"
fi

source $controlfolder/control.txt
export PORT_32BIT="Y"
[ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
get_controls

GAMEDIR=/$directory/ports/nfsug1

> "$GAMEDIR/log.txt" && exec > >(tee "$GAMEDIR/log.txt") 2>&1

cd $GAMEDIR

# The player's installed PC game, patched to version 1.4: the US or European exe, or the copy-protected one EA's
# patch installs (README.md).
export NFSU_DATA="$GAMEDIR/gamedata"
if [ -z "$(find "$NFSU_DATA" -maxdepth 1 -iname 'speed.exe' 2>/dev/null)" ]; then
  pm_message "Copy your installed Need for Speed Underground (PC, patched to version 1.4) into ports/nfsug1/gamedata. See README.md."
  sleep 10
  pm_finish
  exit 1
fi
# Settings (nfsu.cfg), the log (nfsu.log) and registry.txt are kept beside the binary.
export NFSU_CONFIG="$GAMEDIR/nfsu.cfg"

export LD_LIBRARY_PATH="/usr/lib32:$LD_LIBRARY_PATH"
# The game reads buttons by position; PortMaster maps pads by label, so these pads get their own lines.
export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig
190000004b4800000011000000010000,GO-Super Gamepad,a:b0,b:b1,x:b3,y:b2,back:b12,start:b13,leftstick:b14,rightstick:b15,guide:b16,dpleft:b10,dpdown:b9,dpright:b11,dpup:b8,leftshoulder:b4,lefttrigger:b6,rightshoulder:b5,righttrigger:b7,leftx:a0,lefty:a1,rightx:a2,righty:a3,platform:Linux,
19000000010000000100000000010000,Deeplay-keys,a:b4,b:b3,x:b5,y:b6,back:b9,start:b10,guide:b11,leftstick:b12,rightstick:b15,leftshoulder:b7,rightshoulder:b8,lefttrigger:b13,righttrigger:b14,dpleft:h0.8,dpdown:h0.4,dpright:h0.2,dpup:h0.1,leftx:a0,lefty:a1,rightx:a2,righty:a3,platform:Linux,
060000006d750000010700006f730000,muOS-Keys,a:b3,b:b2,x:b5,y:b4,leftshoulder:b6,rightshoulder:b7,lefttrigger:b8,righttrigger:b9,guide:b12,start:b11,back:b10,dpup:h0.1,dpleft:h0.8,dpright:h0.2,dpdown:h0.4,volumedown:b0,volumeup:b1,leftx:a0,lefty:a1,platform:Linux,"

# Swap for the game's memory: a 512 MB file on the card, used only when the device has less than 256 MB of swap. A
# failed swapon is logged and the game runs without it. The swap is switched off again when the game exits.
SWAP_FILE="$GAMEDIR/.swapfile"
SWAP_TOTAL=$(awk '/SwapTotal/ {print int($2/1024)}' /proc/meminfo 2>/dev/null)
if [ "${SWAP_TOTAL:-0}" -lt 256 ] && [ -f "$SWAP_FILE" ]; then
  if $ESUDO mkswap "$SWAP_FILE" >/dev/null 2>&1 && $ESUDO swapon "$SWAP_FILE"; then
    echo "swap: $SWAP_FILE on"
  else
    echo "swap: could not enable $SWAP_FILE; running without it"
  fi
fi

$ESUDO chmod +x "$GAMEDIR/nfsu.armhf"

$GPTOKEYB2 "nfsu.armhf" > /dev/null 2>&1 &
pm_platform_helper "$GAMEDIR/nfsu.armhf"

./nfsu.armhf

[ -f "$SWAP_FILE" ] && $ESUDO swapoff "$SWAP_FILE" 2>/dev/null

pm_finish
