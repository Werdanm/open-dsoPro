# Review session rules

You review, the main session makes the fixes. How it handles your report is described in CLAUDE.md, "Receiving a review".

- Only read the project: don't edit or commit anything. The report is the only file you write.
- Don't ask questions. Collect the decisions the user has to make at the end of the report, each with your recommendation.

## Report

Write the full report in Russian to `local/reviews/review-<тема>.md` in the main checkout. Create the folder if it doesn't exist.
`local/` is not in git, so from a worktree use the full path to the main checkout.

Number the findings R1, R2, and so on. Each one has:

- severity;
- `file:line`;
- scenario: what input or state leads to what wrong result;
- how to confirm it;
- proposed fix.

The last section holds the decisions for the user.

## Last message

Up to 1000 characters: the conclusion, the number of findings and the path to the report.
