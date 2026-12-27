#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
# SPDX-License-Identifier: CC-BY-NC-ND-4.0

"""Compile the Qt themes in this directory to ../resources/themes/*.qss.

Each theme overrides variables in _template.scss, which contains the actual stylesheet. The files are valid SCSS, but
only the parts of the language that they use are supported, and anything else is reported as an error:

  @use 'template' with ($name: value, ...);   In themes. Values are #rrggbb colors or quoted strings.
  $name: value !default;                      Variable that themes can override.
  $name: value;                               Variable that themes can't override.
  @if $name == "string" { ... }               At the top level only, without @else.
  parent, parent { child, child { ... } }     Nested rules, without &.
  color.mix($color, $color, 15%)              The colors can't be the result of another mix.
  #{$name}                                    Inside quoted strings and /*! */ comments.
  #{"string"}                                 Writes the string without its quotes, for Qt syntax that isn't valid SCSS.
  // and /* */ comments                       Removed, except for /*! */ comments.

The output is identical to Dart Sass with --style=compressed.
"""

import colorsys
import re
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional

THEMES_DIR = Path(__file__).resolve().parent
OUTPUT_DIR = THEMES_DIR.parent / "resources" / "themes"

KEPT_COMMENT = r"/\*!.*?\*/"
QUOTED_STRING = r'"[^"]*"'
HEX_COLOR = r"#[0-9a-f]{6}"
NUMBER = r"-?\d+(?:\.\d+)?(?:px|em|%)?"
WORD = r"[a-zA-Z][a-zA-Z-]*"

# #{$name} or #{"string"}. The string can contain more interpolations.
INTERPOLATION = rf'#\{{(?:{QUOTED_STRING}|[^"}}]*)\}}'

# A kept comment, or any text up to the ; { or } which ends it. Strings and interpolations can contain those characters.
STATEMENT = re.compile(
    rf'\s*(?:(?P<comment>{KEPT_COMMENT})|(?P<text>(?:{QUOTED_STRING}|{INTERPOLATION}|[^"{{}};])*)(?P<end>[;{{}}]))',
    re.DOTALL)

# One of the space-separated parts of a declaration's value. Function calls and strings can contain spaces.
VALUE_PART = re.compile(rf"[\w.]+\([^)]*\)|{INTERPOLATION}|{QUOTED_STRING}|\S+")

SELECTOR = re.compile(r"[\w.:-]+(?: [\w.:-]+)*")

# Colors which Dart Sass doesn't write in hex. It uses the name of any color where that's no longer than the hex value,
# but these are the only names that the themes need.
SPECIAL_COLORS = {
    "transparent": "rgba(0,0,0,0)",
    "#808080": "gray",
    "#c0c0c0": "silver",
}


class ThemeError(Exception):
    pass


@dataclass
class Statement:
    text: str
    children: Optional[List["Statement"]] = None  # Contents of the { } block, if there is one.


def strip_comments(source):
    def replace(match):
        text = match[0]
        is_kept = text.startswith(('"', "/*!"))
        return text if is_kept else ""

    # Strings are matched so that anything resembling a comment inside them is left alone.
    return re.sub(rf"{QUOTED_STRING}|//[^\n]*|/\*.*?\*/", replace, source, flags=re.DOTALL)


def parse_theme(source):
    """Return the comments at the top of a theme, and a dictionary of the variables it overrides."""
    match = re.fullmatch(r"(.*?)@use 'template'(?: with \((.*)\))?;\s*", strip_comments(source), re.DOTALL)
    if not match:
        raise ThemeError("expected only comments and @use 'template' with (...);")

    header, override_list = match.groups(default="")
    comments = "".join(re.findall(KEPT_COMMENT, header, re.DOTALL))
    other_text = re.sub(KEPT_COMMENT, "", header, flags=re.DOTALL).strip()
    if other_text:
        raise ThemeError(f"unsupported text before @use 'template': {other_text}")

    overrides = {}
    for override in override_list.split(","):
        override = override.strip()
        if not override:
            continue  # After the trailing comma.

        match = re.fullmatch(rf"\$([\w-]+):\s*({HEX_COLOR}|{QUOTED_STRING})", override)
        if not match:
            raise ThemeError(f"unsupported override: {override}")
        name, value = match.groups()
        if name in overrides:
            raise ThemeError(f"duplicate override: ${name}")
        overrides[name] = value

    return comments, overrides


def parse_statements(source):
    """Parse the template to a list of statements. Statements with a { } block contain their own list."""
    source = strip_comments(source).strip()
    statements = []
    open_blocks = [statements]  # The innermost block is last.
    position = 0
    while position < len(source):
        match = STATEMENT.match(source, position)
        if not match:
            raise ThemeError(f"can't parse: {source[position:position + 80].strip()}")
        position = match.end()

        if match["comment"]:
            open_blocks[-1].append(Statement(match["comment"]))
            continue

        text = match["text"].strip()
        if match["end"] == ";":
            open_blocks[-1].append(Statement(text))
        elif match["end"] == "{":
            block = Statement(text, children=[])
            open_blocks[-1].append(block)
            open_blocks.append(block.children)
        else:
            if text:
                raise ThemeError(f"missing ; after: {text}")
            if len(open_blocks) == 1:
                raise ThemeError("} without a matching {")
            open_blocks.pop()

    if len(open_blocks) > 1:
        raise ThemeError("{ without a matching }")
    return statements


class Template:
    """Compiles the template's statements using one theme's overrides.

    Variables are stored as they are written in the source, and colors are only shortened when they are used in a
    declaration. Interpolated colors aren't shortened, so the palette comment always contains #rrggbb.
    """

    def __init__(self, overrides):
        self.variables = dict(overrides)
        self.overridable = set()

    def compile(self, statements):
        output = ""
        for statement in statements:
            text = statement.text
            if text.startswith("/*!"):
                output += self.interpolate(text)
            elif text == "@use 'sass:color'":
                continue  # color.mix() is always available.
            elif text.startswith("$"):
                self.assign_variable(text)
            elif statement.children is None:
                raise ThemeError(f"unsupported statement: {text}")
            elif text.startswith("@if "):
                if self.evaluate_condition(text):
                    output += self.compile(statement.children)
            else:
                output += self.compile_rule(statement)
        return output

    def assign_variable(self, text):
        match = re.fullmatch(r"\$([\w-]+):\s*(.+?)(\s*!default)?", text)
        if not match:
            raise ThemeError(f"unsupported variable: {text}")

        name, value, is_default = match.groups()
        if is_default:
            self.overridable.add(name)
            if name in self.variables:
                return  # Overridden by the theme.
        self.variables[name] = self.evaluate(value)

    def evaluate_condition(self, text):
        match = re.fullmatch(rf"@if (\$[\w-]+) == ({QUOTED_STRING})", text)
        if not match:
            raise ThemeError(f"unsupported condition: {text}")
        variable, expected = match.groups()
        return self.evaluate(variable) == expected

    def compile_rule(self, statement, parents=None):
        selectors = [selector.strip() for selector in statement.text.split(",")]
        for selector in selectors:
            if not SELECTOR.fullmatch(selector):
                raise ThemeError(f"unsupported selector: {selector}")
        if parents:
            selectors = [f"{parent} {selector}" for parent in parents for selector in selectors]

        declarations = []
        nested_rules = ""
        for child in statement.children:
            if child.children is None:
                declarations.append(self.compile_declaration(child.text))
            else:
                nested_rules += self.compile_rule(child, selectors)

        if not declarations:
            return nested_rules
        return ",".join(selectors) + "{" + ";".join(declarations) + "}" + nested_rules

    def compile_declaration(self, text):
        match = re.fullmatch(rf"({WORD}):\s*(.+)", text, re.DOTALL)
        if not match:
            raise ThemeError(f"unsupported declaration: {text}")
        name, value = match.groups()
        parts = [shorten_color(self.evaluate(part)) for part in VALUE_PART.findall(value)]
        return f"{name}:{' '.join(parts)}"

    def evaluate(self, value):
        if match := re.fullmatch(r"\$([\w-]+)", value):
            name = match[1]
            if name not in self.variables:
                raise ThemeError(f"undefined variable: {value}")
            return self.variables[name]

        if match := re.fullmatch(r"color\.mix\((\S+), (\S+), (\d\d?|100)%\)", value):
            color1, color2, percent = match.groups()
            return mix_colors(self.evaluate(color1), self.evaluate(color2), int(percent) / 100)

        if match := re.fullmatch(rf"#\{{({QUOTED_STRING})\}}", value):
            return self.interpolate(match[1].strip('"'))

        if re.fullmatch(rf"{QUOTED_STRING}|url\({QUOTED_STRING}\)", value):
            return self.interpolate(value)

        if re.fullmatch(rf"{HEX_COLOR}|{NUMBER}|{WORD}", value):
            return value

        raise ThemeError(f"unsupported value: {value}")

    def interpolate(self, text):
        return re.sub(r"#\{(.*?)\}", lambda match: self.evaluate(match[1]).strip('"'), text)


def mix_colors(color1, color2, weight):
    """Mix two #rrggbb colors, where weight is how much of color1 to use, from 0 to 1."""
    for color in (color1, color2):
        if not re.fullmatch(HEX_COLOR, color):
            raise ThemeError(f"can't mix color: {color}")

    channels1 = bytes.fromhex(color1[1:])
    channels2 = bytes.fromhex(color2[1:])
    mixed = [round(a * weight + b * (1 - weight), 10) for a, b in zip(channels1, channels2)]
    if all(channel.is_integer() for channel in mixed):
        return "#" + bytes(int(channel) for channel in mixed).hex()

    # Hex can't represent fractions. Dart Sass keeps them, and uses the shorter of rgb() and hsl().
    red, green, blue = mixed
    hue, lightness, saturation = colorsys.rgb_to_hls(red / 255, green / 255, blue / 255)
    rgb = f"rgb({format_number(red)},{format_number(green)},{format_number(blue)})"
    hsl = f"hsl({format_number(hue * 360)},{format_number(saturation * 100)}%,{format_number(lightness * 100)}%)"
    return min(rgb, hsl, key=len)


def format_number(value):
    """Format with up to 10 decimal places, like Dart Sass."""
    return f"{value:.10f}".rstrip("0").rstrip(".")


def shorten_color(value):
    """Return the shortest way to write a color, e.g. #fff for #ffffff. Other values are returned unchanged."""
    if value in SPECIAL_COLORS:
        return SPECIAL_COLORS[value]
    return re.sub(r"^#(.)\1(.)\2(.)\3$", r"#\1\2\3", value)


def compile_theme(theme_source, template_statements):
    comments, overrides = parse_theme(theme_source)
    template = Template(overrides)
    stylesheet = template.compile(template_statements)
    for name in overrides:
        if name not in template.overridable:
            raise ThemeError(f"${name} is not a !default variable in the template")
    return comments + stylesheet + "\n"


def main():
    path = THEMES_DIR / "_template.scss"
    try:
        template_statements = parse_statements(path.read_text(encoding="utf-8"))
        for path in sorted(THEMES_DIR.glob("[!_]*.scss")):
            output_path = OUTPUT_DIR / f"{path.stem}.qss"
            print(f"Generating {output_path.name} from {path.name}")
            stylesheet = compile_theme(path.read_text(encoding="utf-8"), template_statements)
            output_path.write_bytes(stylesheet.encode("utf-8"))  # As bytes, so that Windows doesn't write CRLF.
    except ThemeError as error:
        sys.exit(f"Error while compiling {path.name}: {error}")


if __name__ == "__main__":
    main()
