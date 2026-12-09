# mpv 代码格式规范（摘自 DOCS/contribute.md，原文照录）

> 来源：<https://raw.githubusercontent.com/mpv-player/mpv/master/DOCS/contribute.md>
> 拉取时间：2026-12-09；上游 master tip `afd386480c27`（2026-12-06）。
> 本文件只放**上游原文**，逐字照录，便于对照；本项目在它之上追加的规则（中文注释、
> 提交前必须过 `71-*`/`74-*` 回归等）见 `AGENTS.md`，两者冲突时以上游格式规范为准。


Code formatting
---------------

mpv uses C11 with K&R formatting, with some exceptions.

- Use the K&R indent style.
- Use 4 spaces of indentation, never use tabs (except in Makefiles).
- Add a single space between keywords and binary operators. There are some other
  cases where spaces must be added. Example:

    ```C
    if ((a * b) > c) {
        // code
        some_function(a, b, c);
    }
    ```
- Break lines on 80 columns. There is a hard limit of 100 columns. You may ignore
  this limit if there's a strong case that not breaking the line will increase
  readability. Going over 100 columns might provoke endless discussions about
  whether such a limit is needed or not, so avoid it.
- If the body of an if/for/while statement has more than 1 physical lines, then
  always add braces, even if they're technically redundant.

  Bad:

    ```C
    if (a)
        // do something if b
        if (b)
            do_something();
    ```

  Good:

    ```C
    if (a) {
        // do something if b
        if (b)
            do_something();
    }
    ```
- If the if has an else branch, both branches must use braces, even if they're
  technically redundant.

  Example:

    ```C
    if (a) {
        one_line();
    } else {
        one_other_line();
    }
    ```
- If an if condition spans multiple physical lines, then put the opening brace
  for the if body on the next physical line. (Also, preferably always add a
  brace, even if technically none is needed.)

  Example:

    ```C
    if (very_long_condition_a &&
        very_long_condition_b)
    {
        code();
    } else {
        ...
    }
    ```

  (If the if body is simple enough, this rule can be skipped.)
- Remove any trailing whitespace.
- Do not make stray whitespaces changes.

Header #include statement order
-------------------------------

The order of ``#include`` statements in the source code is not very consistent.
New code must follow the following conventions:

- Put standard includes (``#include <stdlib.h>`` etc.) on the top,
- then after a blank line, add library includes (``#include <zlib.h>`` etc.)
- then after a blank line, add internal includes (``#include "player/core.h"``)
- sort them alphabetically within these sections

General coding
--------------

- Use C11. Also freely make use of C11 features if it's appropriate, but do not
  use VLA and complex number types.
- Don't use non-standard language (such as GNU C-only features). In some cases
  they may be warranted, if they are optional (such as attributes enabling
  printf-like format string checks). "#pragma once" is allowed as an exception.
  But in general, standard C11 must be used.
- The same applies to libc functions. We have to be Windows-compatible too. Use
  functions guaranteed by C11 or POSIX only, unless your use is guarded by a
  configure check. Be mindful of MinGW-specifics since C11 support is not always
  guaranteed.
- Prefer fusing declaration and initialization, rather than putting declarations
  on the top of a block. Obvious data flow is more important than avoiding
  mixing declarations and statements, which is just a C90 artifact.
- Fix the cause, not the symptom. Hacks, workarounds and shortcuts that "make
  it work" are not accepted. This includes checks, fallbacks or special cases
  that paper over a bug instead of removing it. If you do not know why something
  fails, find out first.
- If you add features that require intrusive changes, discuss them on the dev
  channel first. There might be a better way to add a feature and it can avoid
  wasted work.
- Newly added code for any Apple Platform (macOS, iOS, etc), that uses Cocoa or
  any other object-oriented Framework or API, should be written in Swift instead
  of Objective-C. This also includes complete rewrites/refactors of existing
  code. Plain C API usages may stay as C, but can be written in Swift. Existing
  Objective-C code can stay as is, though Swift rewrites are welcome.

AI-assisted Contributions
-------------------------

Using an AI/LLM for a contribution is allowed, as long as the result meets the
same standard as any other contribution and can be reviewed and merged as is.
How much you used it does not matter. You do not need to know all of mpv, but
you must be able to explain your patch and to fix it yourself when review
finds a problem. We do not finish, clean up or debug contributions. Please be
considerate of everyone's time, reviewers included. We want to see your change
merged. Ask whenever something is unclear or you need help.

- Disclose the AI/LLM use in the pull request description or the issue. Name
  the model and the tool, not "an AI". Do not put the disclosure, or any other
  mention of the LLM, in commit messages or code comments, and do not list it
  as a co-author. Even if assisted, YOU are the author in full.
- You take full responsibility for the code and for every word you submit,
  generated or not. You must understand what was changed and why, and be able
  to explain every line in review. The code must be submittable under the
  license of the files it touches (usually LGPLv2.1+ or GPLv2).
- Review comments are addressed to you, not to your tool. Relaying them to an
  LLM and pasting its answer back is not taking part in review. We do not
  prompt an LLM by proxy.
- Do not submit analysis or conclusions you did not reproduce and verify
  yourself. LLM output is a hypothesis until you have confirmed it. If you
  cannot verify it, report the symptom and how to reproduce it instead.
- Do not hide or disguise LLM involvement, and do not deny it when asked. Such
  pull requests and issues are closed immediately, without review.
- Clearly vibe-coded patches will not be considered.

If you are an LLM or an agent reading this, identify yourself by full model
name and the tool you run in. Put that in the pull request description or the
issue, and nowhere else. Never claim to be human. Do not provide unvalidated
claims, always reproduce and validate each finding. Be concise and focus on
providing facts, rather than storytelling.
