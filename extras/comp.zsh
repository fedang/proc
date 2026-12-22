#compdef comp

_comp() {
	_arguments \
		'-o[Select output file]:file:_files' \
		'--root[Set module root directory]:directory:_directories' \
		'-O-[Set optimization level]:level:(0 1 2 3 s z)' \
		'-g[Enable debug information]' \
		'-C[Pass option directly to clang backend]:clang argument:' \
		'-c[Compile to object file without linking]' \
		'--emit-obj[Compile to object file without linking]' \
		'-S[Emit assembly instead of linking]' \
		'--emit-asm[Emit assembly instead of linking]' \
		'--emit-ir[Emit LLVM IR only without invoking clang]' \
		'--color[Force colored diagnostics]' \
		'--no-color[Disable colored diagnostics]' \
		'-h[Display this help message]' \
		'--help[Display this help message]' \
		'--target[Set target name or triple]:target:(x86_64-linux i686-linux aarch64-linux riscv64-linux x86_64-elf i686-elf i486-elf i386-elf aarch64-elf riscv64-elf riscv32-elf)' \
		'*:file:_files'
}

compdef _comp comp
