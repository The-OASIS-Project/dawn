#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# By contributing to this project, you agree to license your contributions
# under the GPLv3 (or any later version) or any future licenses chosen by
# the project author(s).
#
# The repo's own review, for an agent that runs unattended: its review
# procedure (the repo's .claude/skills/review/SKILL.md) as instructions, and
# the review agents it names (from the repo [reviewers] agents points at) as
# subagents.  Both are read from the mirrors at their base branches, like
# CLAUDE.md, so nothing a task writes changes them.  Neither is loaded as a
# Claude Code skill or agent file: their frontmatter could approve tools
# (`allowed-tools`) or widen what an agent does (`memory`, `mcpServers`,
# `model`), so only a definition's name, description, tools and text are used.

import json
import logging

from claude_agent_sdk import AgentDefinition

from .repos import Repos

log = logging.getLogger("agent-gateway")

REVIEW_PROCEDURE = ".claude/skills/review/SKILL.md"
REVIEW_PROCEDURE_CAP = 32 * 1024
AGENT_FILE_CAP = 64 * 1024

# Put after the repo's CLAUDE.md, ahead of the procedure itself.
REVIEW_INTRO = (
   "\n\nThe repository's review procedure (its .claude/skills/review/SKILL.md).  {agents}  "
   "You are unattended: when the repository's rules call for a review of your work, run "
   "this procedure in its auto-fix mode before your report (fix what its triage says to "
   "fix, without waiting for a confirmation), and put its findings table in your report, "
   "with each finding you didn't fix and why.  Where it leaves git to the developer, that "
   "is for a developer at a terminal: here your commits are pre-approved (the start of "
   "your instructions), so commit your work, and never push.\n\n")
AGENTS_THERE = "The review agents it lists are available to the Agent tool by name."
AGENTS_ABSENT = ("Its review agents aren't available here: review the change yourself through "
                 "each lens it lists.")


def split_frontmatter(text: str) -> tuple[dict, str]:
   """A markdown file's `---` frontmatter (`key: value` lines, a quoted value
   read as JSON) and the text after it; no frontmatter is {} and the text."""
   if not text.startswith("---\n"):
      return {}, text
   end = text.find("\n---\n", 3)
   if end < 0:
      return {}, text
   meta = {}
   for line in text[4:end].splitlines():
      key, sep, value = line.partition(":")
      if not sep:
         continue
      value = value.strip()
      if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
         try:
            value = json.loads(value)
         except ValueError:
            value = value[1:-1]
      meta[key.strip()] = value
   return meta, text[end + 5:]


def agent_definition(text: str) -> tuple[str, AgentDefinition] | None:
   """An agent file as a subagent: its name, description, tools (a list only
   narrows) and text.  Every other key is left out.  None without a name,
   description or text."""
   meta, body = split_frontmatter(text)
   name, description = meta.get("name"), meta.get("description")
   if not isinstance(name, str) or not name or not isinstance(description, str) or \
         not description or not body.strip():
      return None
   # "A, B" or "[A, B]"; empty (a YAML block list this parser doesn't read)
   # inherits the agent's tools rather than leaving none.
   tools = meta.get("tools")
   tools = [t.strip().strip("'\"") for t in tools.strip("[]").split(",") if t.strip()] \
      if isinstance(tools, str) else None
   tools = tools or None
   return name, AgentDefinition(description=description, prompt=body.strip(), tools=tools)


async def load(repos: Repos, source: dict | None, repo: str, base: str) -> tuple[str, dict]:
   """The text to add to the agent's instructions for @repo's review (REVIEW_INTRO
   and its procedure, "" when it has none) and the agents the procedure names
   from @source ({} without one)."""
   skill = await repos.base_file(repo, base, REVIEW_PROCEDURE, REVIEW_PROCEDURE_CAP)
   if not skill:
      return "", {}
   _, procedure = split_frontmatter(skill)
   agents = {}
   if source:
      src, folder, src_base = source["repo"], source["path"], source["base"]
      for fname in await repos.base_names(src, src_base, folder):
         name = fname[:-3] if fname.endswith(".md") else ""
         if not name or f"**{name}**" not in procedure:
            continue  # only the agents the procedure lists (by name, in bold)
         text = await repos.base_file(src, src_base, f"{folder}/{fname}", AGENT_FILE_CAP)
         d = agent_definition(text) if text else None
         if d is None:
            log.warning("%s: %s/%s isn't an agent definition: not loaded", src, folder, fname)
            continue
         agents[d[0]] = d[1]
   intro = REVIEW_INTRO.format(agents=AGENTS_THERE if agents else AGENTS_ABSENT)
   return intro + procedure.strip(), agents
