#!/bin/sh

set -e

player=atariaudio

. $(dirname "$0")/../common/header.sh

#

export PLAYER_ENDIAN=little

TESTMOD="${top_srcdir}/testdata/Enchanted_Land.sndh"
TESTMD5_LITTLE=f8e7eaa6118825a47bd7f9ad6c0f6750
SUBSONG=8

TEST_NAME="AtariAudio + subsong"
TEST="${PLAYER} \"${TESTMOD}\" ${SUBSONG} | ${MD5}"
EXPECTED_OUTPUT=$TESTMD5_LITTLE
. $(dirname "$0")/../common/check.sh

exit 0
