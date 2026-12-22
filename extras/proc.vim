" Vim syntax file
" Language:     Proc
" Maintainer:   Federico Angelilli <code@fedang.com>

if exists("b:current_syntax")
	finish
endif

syn keyword procKeyword proc struct macro type sig attr module import
syn keyword procKeyword var let
syn keyword procKeyword if else return while break continue

" Literals
syn match procEscape display contained /\\./
syn region procString matchgroup=procStringDelimiter start=+"+ skip=+\\\\\|\\"+ end=+"+ contains=procEscape,@Spell
syn keyword procBoolean true false
syn match procNumber display "\<[0-9][0-9A-Za-z]*"

" Builtin types
syn keyword procType i8 i16 i32 i64 int
syn keyword procType u8 u16 u32 u64 uint
syn keyword procType bool void range never

" Operators
syn match procOperator display "\%(<<=\|>>=\|==\|!=\|<=\|>=\|&&\|||\|<<\|>>\|->\|+=\|-=\|\*=\|\/=\|%=\|&=\||=\|\^=\|\.\.\)"
syn match procOperator display "[=+*/%&|^!<>-]"

" Attributes
syn match procAttribute display "#\h\w*\%(\.\h\w*\)*"

" Macros
syn match procMacro display "@\h\w*\%(\.\h\w*\)*"

syn cluster procCode contains=procKeyword,procType,procBoolean,procNumber,procString,procOperator,procAttribute,procMacro,procAttributeGroup,procMacroGroup,procParenGroup,procComment

syn region procParenGroup contained transparent start="(" end=")" contains=@procCode
syn region procAttributeGroup matchgroup=procAttribute start="#(" end=")" transparent contains=@procCode
syn region procMacroGroup matchgroup=procMacro start="@(" end=")" transparent contains=@procCode

syn keyword procTodo contained TODO FIXME XXX NOTE
syn region procComment start="//" end="$" contains=procTodo,@Spell

hi def link procKeyword Keyword
hi def link procEscape SpecialChar
hi def link procString String
hi def link procStringDelimiter String
hi def link procBoolean Boolean
hi def link procNumber Number
hi def link procType Type
hi def link procOperator Operator
hi def link procAttribute PreProc
hi def link procMacro StorageClass
hi def link procTodo Todo
hi def link procComment Comment

let b:current_syntax = "proc"
