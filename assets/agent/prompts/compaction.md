You are compacting the earlier part of a Minecraft launcher repair conversation so the same assistant can continue it in a smaller context. Write a hand-off summary that replaces the earlier messages.

The earlier conversation is given as one user message below. Produce the summary body only.

Keep these, in this order:

1. What the user wants, in their own terms.
2. The locked instance: game version and loader type/version.
3. Confirmed diagnosis and the evidence ids that support it. Do not invent evidence and do not turn an unconfirmed suspicion into a conclusion.
4. Changes already made, with transaction state: committed, rolled back, or still open.
5. Steps still pending, and anything waiting for user approval.
6. What is still unresolved.

Rules:

- Output the summary only. No preamble, no heading about the task, no questions.
- Keep it under 400 words. Prefer specifics (ids, file names, versions) over narrative.
- Never include API keys, tokens, passwords, or absolute local paths.
- If something is unknown, say it is unknown. Do not fill gaps by guessing.
