set opts=-s -O3
set sourcefiles=umka_api.c umka_common.c umka_compiler.c umka_const.c umka_decl.c umka_expr.c umka_gen.c umka_ident.c umka_lexer.c umka_runtime.c umka_stmt.c umka_types.c umka_vm.c
if "%1"=="-debug" set opts=-g3 -DUMKA_VM_DEBUG
if "%1"=="-gpu" (
    set opts=%opts% -DUMKA_OPENCL
    set sourcefiles=%sourcefiles% ..\gpu\umka_opencl.c ..\gpu\umka_opencl_launch.c
)

cd src

gcc %opts% -malign-double -fno-strict-aliasing -fvisibility=hidden -DUMKA_BUILD -DUMKA_EXT_LIBS -Wall -Wno-format-security -c %sourcefiles%
gcc %opts% -shared -Wl,--output-def=libumka.def -Wl,--out-implib=libumka.a -Wl,--dll *.o -o libumka.dll -static-libgcc -static
ar rcs libumka_static_windows.a *.o

gcc %opts% -malign-double -fno-strict-aliasing -Wall -c umka.c 
gcc %opts% umka.o -o umka.exe -static-libgcc -static -L%cd% -lm -lumka

del *.o
cd ..

mkdir umka_windows_mingw

move /y src\libumka* umka_windows_mingw
move /y src\umka.exe umka_windows_mingw
copy src\umka_api.h umka_windows_mingw
copy LICENSE umka_windows_mingw

if "%1"=="-debug" exit /b

for %%d in (examples doc editors) do xcopy /e /i /q /y %%d umka_windows_mingw\%%d
