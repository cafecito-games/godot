"""Functions used to generate source files during build time"""

import methods


def make_parity_fixture_header(target, source, env):
    """Embed the A* parity fixture as a raw string literal.

    The fixture pins this module's search against the implementation it has to
    agree with, so the test must be able to replay it wherever the binary runs.
    Embedding it keeps that independent of the working directory and of whatever
    data happens to be shipped beside the executable.
    """
    with open(str(source[0]), "r", encoding="utf-8") as fixture:
        contents = fixture.read()

    with methods.generated_wrapper(str(target[0])) as file:
        file.write("inline constexpr const char *ASTAR_PARITY_FIXTURE_JSON = ")
        file.write(methods.to_raw_cstring(contents))
        file.write(";\n")
