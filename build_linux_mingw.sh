#!/bin/sh -e

gccwflags="-Wall -Wno-format-security"
gccflags="-s -fPIC -O3 -malign-double -fno-strict-aliasing -fvisibility=hidden -DUMKA_BUILD -DUMKA_EXT_LIBS $gccwflags"
sourcefiles="umka_api.c umka_common.c umka_compiler.c umka_const.c   umka_decl.c umka_expr.c
             umka_gen.c umka_ident.c  umka_lexer.c    umka_runtime.c umka_stmt.c umka_types.c umka_vm.c"
if [ "$1" = "-gpu" ]; then gccflags="$gccflags -DUMKA_OPENCL"; sourcefiles="$sourcefiles ../gpu/umka_opencl.c ../gpu/umka_opencl_launch.c"; fi

rm umka_windows_mingw -rf

cd src

rm -f *.o *.a

x86_64-w64-mingw32-gcc $gccflags -c $sourcefiles
x86_64-w64-mingw32-gcc -s -shared -fPIC -static-libgcc *.o -o libumka.dll -lm
ar rcs libumka_static_windows.a *.o

x86_64-w64-mingw32-gcc $gccflags -c umka.c
x86_64-w64-mingw32-gcc -s umka.o -o umka.exe -static-libgcc -lm -L. -lumka -Wl,-rpath,'$ORIGIN'

rm -f *.o

cd ..

mkdir umka_windows_mingw

mv src/libumka* src/umka.exe umka_windows_mingw/
cp src/umka_api.h LICENSE umka_windows_mingw/
cp -r examples doc editors umka_windows_mingw/

echo Build finished
