# FFmpeg 编码规范（摘自 doc/developer.texi，原文摘录）

## Code formatting conventions

There are the following guidelines regarding the code style in files:

- ize
-
Indent size is 4.

-
The TAB character is forbidden outside of Makefiles as is any
form of trailing whitespace. Commits containing either will be
rejected by the git repository.

-
You should try to limit your code lines to 80 characters; however, do so if
and only if this improves readability.

-
K&R coding style is used.
 itemize
The presentation is one inspired by 'indent -i4 -kr -nut'.

### Examples
Some notable examples to illustrate common code style in FFmpeg:

- ize

-
Space around assignments and after
`if`/`do`/`while`/`for` keywords:

 c, good
// Good
if (condition)
    av_foo();
 example

 c, good
// Good
for (size_t i = 0; i < len; i++)
    av_bar(i);
 example

 c, good
// Good
size_t size = 0;
 example

However no spaces between the parentheses and condition, unless it helps
readability of complex conditions, so the following should not be done:

 c, bad
// Bad style
if ( condition )
    av_foo();
 example

-
No unnecessary parentheses, unless it helps readability:

 c, good
// Good
int fields = ilace ? 2 : 1;
 example

-
Don't wrap single-line blocks in braces. Use braces only if there is an accompanying else statement. This keeps future code changes easier to keep track of.

 c, good
// Good
if (bits_pixel == 24) @{
    avctx->pix_fmt = AV_PIX_FMT_BGR24;
@} else if (bits_pixel == 8) @{
    avctx->pix_fmt = AV_PIX_FMT_GRAY8;
@} else
    return AVERROR_INVALIDDATA;

 example

-
Avoid assignments in conditions where it makes sense:

 c, good
// Good
video_enc->chroma_intra_matrix = av_mallocz(sizeof(*video_enc->chroma_intra_matrix) * 64)
if (!video_enc->chroma_intra_matrix)
    return AVERROR(ENOMEM);
 example

 c, bad
// Bad style
if (!(video_enc->chroma_intra_matrix = av_mallocz(sizeof(*video_enc->chroma_intra_matrix) * 64)))
    return AVERROR(ENOMEM);
 example

 c, good
// Ok
while ((entry = av_dict_iterate(options, entry)))
    av_log(ctx, AV_LOG_INFO, "Item '%s': '%s'\n", entry->key, entry->value);
 example

-
When declaring a pointer variable, the `*` goes with the variable not the type:

 c, good
// Good
AVStream *stream;
 example

 c, bad
// Bad style
AVStream* stream;
 example

-
When sensible, prefer a narrow variable scope, especially in for loops:

 c, good
// Good
for (unsigned i = 0; i < submix->nb_elements; i++) @{
    // Do something...
@}
 example

 c, bad
// Bad style
unsigned i;
//...
for (i = 0; i < submix->nb_elements; i++) @{
    // Do something...
@}
 example

 itemize

If you work on a file that does not follow these guidelines consistently,
change the parts that you are editing to follow these guidelines but do
not make unrelated changes in the file to make it conform to these.

### Vim configuration
In order to configure Vim to follow FFmpeg formatting conventions, paste
the following snippet into your `.vimrc`:

" indentation rules for FFmpeg: 4 spaces, no tabs
set expandtab
set shiftwidth=4
set softtabstop=4
set cindent
set cinoptions=(0
" Allow tabs in Makefiles.
autocmd FileType make,automake set noexpandtab shiftwidth=8 softtabstop=8
" Trailing whitespace and tabs are forbidden, so highlight them.
highlight ForbiddenWhitespace ctermbg=red guibg=red
match ForbiddenWhitespace /\s\+$\|\t/
" Do not highlight spaces at the end of line while typing on that line.
autocmd InsertEnter * match ForbiddenWhitespace /\t\|\s\+\%#\@@<!$/
 example

### Emacs configuration
For Emacs, add these roughly equivalent lines to your `.emacs.d/init.el`:

(c-add-style "ffmpeg"
             '("k&r"
               (c-basic-offset . 4)
               (indent-tabs-mode . nil)
               (show-trailing-whitespace . t)
               (c-offsets-alist
                (statement-cont . (c-lineup-assignments +)))
               )
             )
(setq c-default-style "ffmpeg")
 lisp

## Comments
Use the JavaDoc/Doxygen  format (see examples below) so that code documentation
can be generated automatically. All nontrivial functions should have a comment
above them explaining what the function does, even if it is just one sentence.
All structures and their member variables should be documented, too.

Avoid Qt-style and similar Doxygen syntax with `!` in it, i.e. replace
`//!` with `///` and similar.  Also @@ syntax should be employed
for markup commands, i.e. use `@` and not `\param`.

/**
 * @
 * MPEG codec.
 * @ ...
 */

/**
 * Summary sentence.
 * more text ...
 * ...
 */
typedef struct Foobar @{
    int var1; /**< var1 description */
    int var2; ///< var2 description
    /** var3 description */
    int var3;
@} Foobar;

/**
 * Summary sentence.
 * more text ...
 * ...
 * @ my_parameter description of my_parameter
 * @ return value description
 */
int myfunc(int my_parameter)
...
 example

## Naming conventions

Names of functions, variables, and struct members must be lowercase, using
underscores (_) to separate words. For example,
is an acceptable function name and  is not.

Struct, union, enum, and typedeffed type names must use CamelCase. All structs
and unions should be typedeffed to the same name as the struct/union tag, e.g.
{typedef struct AVFoo @{ ... @} AVFoo;}. Enums are typically not
typedeffed.

Enumeration constants and macros must be UPPERCASE, except for macros
masquerading as functions, which should use the function naming convention.

All identifiers in the libraries should be namespaced as follows:
- ize
-
No namespacing for identifiers with file and lower scope (e.g. local variables,
static functions), and struct and union members,

-
The `ff_` prefix must be used for variables and functions visible outside
of file scope, but only used internally within a single library, e.g.
. This prevents name collisions when FFmpeg is statically
linked.

-
For variables and functions visible outside of file scope, used internally
across multiple libraries, use `avpriv_` as prefix, for example,
.

-
All other internal identifiers, like private type or macro names, should be
namespaced only to avoid possible internal conflicts. E.g. `H264_NAL_SPS`
vs. `HEVC_NAL_SPS`.

-
Each library has its own prefix for public symbols, in addition to the
commonly used `av_` (`avformat_` for libavformat,
`avcodec_` for libavcodec, `swr_` for libswresample, etc).
Check the existing code and choose names accordingly.

-
Other public identifiers (struct, union, enum, macro, type names) must use their
library's public prefix (`AV`, `Sws`, or `Swr`).
 itemize

Furthermore, name space reserved for the system should not be invaded.
Identifiers ending in `_t` are reserved by
.
Also avoid names starting with `__` or `_` followed by an uppercase
letter as they are reserved by the C standard. Names starting with `_`
are reserved at the file level and may not be used for externally visible
symbols. If in doubt, just avoid names starting with `_` altogether.

## Miscellaneous conventions

- ize
-
Casts should be used only when necessary. Unneeded parentheses
should also be avoided if they don't make the code easier to understand.
-
Where applicable, SI units shall be used. For example timeouts should use seconds as the fundamental unit not microseconds.
That means a bare value like  must mean 1 second,  means 50 milliseconds. For weight, gram shall be used.
 itemize

 Development Policy

## Code behaviour

 Correctness
The code must be valid. It must not crash, abort, access invalid pointers, leak
memory, cause data races or signed integer overflow, or otherwise cause
undefined behaviour. Error codes should be checked and, when applicable,
forwarded to the caller.

 Thread- and library-safety
Our libraries may be called by multiple independent callers in the same process.
These calls may happen from any number of threads and the different call sites
may not be aware of each other - e.g. a user program may be calling our
libraries directly, and use one or more libraries that also call our libraries.
The code must behave correctly under such conditions.

 Robustness
The code must treat as untrusted any bytestream received from a caller or read
from a file, network, etc. Arbitrary input must never cause unsafe
behavior or a security issue.

Common real-world errors of common formats and codecs should be detected where practical,
reported where appropriate, and handled to produce the best output possible,
for example through error concealment.

All errors must still be handled safely, but if they are detected,
reporting or how they are handled is left to the implementation.

 Memory allocation
The code must use the `av_malloc()` family of functions from
`libavutil/mem.h` to perform all memory allocation, except in special cases
(e.g. when interacting with an external library that requires a specific
allocator to be used).

All allocations should be checked and `AVERROR(ENOMEM)` returned on
failure. A common mistake is that error paths leak memory - make sure that does
not happen.

 stdio
Our libraries must not access the stdio streams stdin/stdout/stderr directly
(e.g. via `printf()` family of functions), as that is not library-safe. For
logging, use `av_log()`.

