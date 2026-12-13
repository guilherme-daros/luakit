# Writes INPUT as a C array, in the shape `xxd -i -n NAME` produces:
#
#   unsigned char NAME[] = { ... };
#   unsigned int NAME_len = <bytes>;
#
# Done here because `xxd -n` is recent (Ubuntu 22.04 does not have it) and xxd
# is not part of a Windows toolchain at all.
#
#   cmake -DINPUT=<file> -DOUTPUT=<header> -DNAME=<symbol> -P luakit-bin2c.cmake

file(READ "${INPUT}" hex HEX)
string(LENGTH "${hex}" digits)
math(EXPR size "${digits} / 2")
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
if(size EQUAL 0)
  set(bytes "0x00") # C++ has no empty arrays; NAME_len still says 0
endif()
file(WRITE "${OUTPUT}" "unsigned char ${NAME}[] = {${bytes}};\nunsigned int ${NAME}_len = ${size};\n")
