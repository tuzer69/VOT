# Issue tracker: GitHub

Задачи и спецификации VOT ведутся в [GitHub Issues](https://github.com/tuzer69/VOT/issues).

## Target and access

- **Хост** — `github.com`.
- **Репозиторий** — `tuzer69/VOT`.
- **Канонический URL** — `https://github.com/tuzer69/VOT`.
- **Доступ** — коннектор GitHub для операций, которые он поддерживает, и `gh` для CLI и API. Чтение репозитория и списка задач через `gh` проверено.

В PowerShell задайте явную цель и сверьте ответ перед первой записью в сессии:

```powershell
$skillTrackerHost = 'github.com'
$skillTrackerPath = 'tuzer69/VOT'
$skillTrackerRepo = "$skillTrackerHost/$skillTrackerPath"
gh repo view $skillTrackerRepo --json nameWithOwner,url,hasIssuesEnabled,isFork,parent,viewerPermission
```

Передавайте `--repo $skillTrackerRepo` каждой команде `gh issue` и `gh pr`. Для `gh api` указывайте `--hostname $skillTrackerHost` и полный путь `repos/$skillTrackerPath/...`. В коннекторе явно выбирайте тот же репозиторий. Перед записью сверяйтесь с запросом пользователя и уже выданными разрешениями.

## Conventions

В примерах замените значения в угловых скобках. Для многострочного Markdown сохраните точный текст во временный файл UTF-8 и передайте его путь в `$skillBodyFile`. Храните файл до подтверждения записи.

- **Создать** — `gh issue create --repo $skillTrackerRepo --title '<заголовок>' --body-file $skillBodyFile`. Сохраните возвращённый URL. После тайм-аута поищите задачу перед повтором.
- **Прочитать** — `gh issue view <номер> --repo $skillTrackerRepo --json number,title,body,state,labels,comments,assignees`. Если нужна полная переписка, дочитайте все страницы комментариев через API.
- **Перечислить** — `gh issue list --repo $skillTrackerRepo --state open --json number,title,body,labels,assignees`. Для полного списка пройдите все страницы API. В ответе REST `/issues` исключайте записи с полем `pull_request`.
- **Прокомментировать** — `gh issue comment <номер> --repo $skillTrackerRepo --body-file $skillBodyFile`.
- **Изменить описание** — перечитайте актуальный текст, внесите нужные изменения и выполните `gh issue edit <номер> --repo $skillTrackerRepo --body-file $skillBodyFile`.
- **Изменить метки** — `gh issue edit <номер> --repo $skillTrackerRepo --add-label '<метка>'` или `gh issue edit <номер> --repo $skillTrackerRepo --remove-label '<метка>'`. Сохраняйте прочие метки.
- **Закрыть** — опубликуйте объяснение отдельным комментарием, проверьте его и выполните `gh issue close <номер> --repo $skillTrackerRepo`.
- **Переоткрыть** — `gh issue reopen <номер> --repo $skillTrackerRepo`.

## Labels and readiness

Если есть `docs/agents/triage-labels.md`, берите строки меток из его таблицы. Если нужная роль отсутствует или сопоставление неоднозначно, укажите, какую роль требуется настроить. Состояние задачи «открыта» или «закрыта» учитывается отдельно от меток.

Перед созданием меток получите полный список через `gh api --hostname $skillTrackerHost --paginate "repos/$skillTrackerPath/labels?per_page=100"`. Добавляйте только согласованные отсутствующие метки командой `gh label create '<метка>' --repo $skillTrackerRepo --description '<назначение>' --color '<шесть шестнадцатеричных цифр>'`. После записи или конфликта заново прочитайте список. Для существующих меток сохраняйте их свойства.

## Parent/child relationships and blockers

Используйте связи GitHub. Для получения числового идентификатора записи выполните `gh api --hostname $skillTrackerHost "repos/$skillTrackerPath/issues/<номер>" --jq .id`. Для записи связи нужен `.id` из ответа API. Номер задачи используется в пути запроса.

- **Добавить дочернюю задачу** — `gh api --hostname $skillTrackerHost --method POST "repos/$skillTrackerPath/issues/<родитель>/sub_issues" -F 'sub_issue_id=<id дочерней задачи>'`.
- **Указать блокирующую задачу** — `gh api --hostname $skillTrackerHost --method POST "repos/$skillTrackerPath/issues/<зависимая задача>/dependencies/blocked_by" -F 'issue_id=<id блокирующей задачи>'`.
- **Проверить блокировки** — прочитайте `.issue_dependencies_summary.blocked_by` у задачи. Если счётчик отсутствует, пройдите все страницы `/issues/<номер>/dependencies/blocked_by` и проверьте состояние каждой блокирующей задачи. При недоступных данных статус блокировки остаётся неизвестным.

Переходите к текстовым связям только после подтверждения, что штатная возможность недоступна. Храните упорядоченный список дочерних задач в родительской, добавляйте `Part of #<родитель>` в дочернюю и `Blocked by: #<номер>` в начало зависимой задачи. Начинайте её после подтверждения, что все указанные блокирующие задачи закрыты.

## Pull requests as a triage surface

**PRs as a request surface: no.** Включайте разбор запросов из PR по явному решению пользователя.

При включённом режиме читайте описание, комментарии и diff через `gh pr view`, `gh pr view --comments` и `gh pr diff` с `--repo $skillTrackerRepo`. Для полного списка открытых PR пройдите все страницы `gh api --hostname $skillTrackerHost --paginate "repos/$skillTrackerPath/pulls?state=open&per_page=100"`. Исключайте PR с `author_association` `OWNER`, `MEMBER` или `COLLABORATOR`. Используйте те же сопоставления ролей.

Задачи и PR имеют общую нумерацию. Для номера без контекста проверьте поле `pull_request` в ответе API задачи. Если запрос завершился ошибкой, тип остаётся неизвестным.

## When a skill says "publish to the issue tracker"

Создайте согласованную задачу в GitHub Issues и верните её URL.

## When a skill says "fetch the relevant ticket"

Получите описание, состояние, метки и относящиеся к задаче комментарии из `tuzer69/VOT`.

## Wayfinding operations

Храните карту и каждую дочернюю задачу в отдельных задачах GitHub. Метки `wayfinder:*` образуют отдельный набор. При первом согласованном использовании проверьте каталог и создайте только нужные для операции отсутствующие метки.

- **Карта** — используйте `wayfinder:map`, разделы `## Notes`, `## Decisions so far` и `## Fog`. Сохраняйте порядок дочерних задач.
- **Дочерняя задача** — добавьте штатную связь или подтверждённую текстовую замену. Используйте `wayfinder:research`, `wayfinder:prototype`, `wayfinder:grilling` или `wayfinder:task`.
- **Выбор задачи** — читайте дочерние задачи в порядке карты. Выберите первую открытую задачу без исполнителя, у которой подтверждено закрытие всех блокирующих задач.
- **Назначение** — перед началом исследования перечитайте выбранную задачу. Первой записью сессии назначьте её на себя через `gh issue edit <номер> --repo $skillTrackerRepo --add-assignee @me` и проверьте назначение. Если задачу уже взяли, повторите выбор.
- **Завершение** — опубликуйте ответ, закройте дочернюю задачу и добавьте краткий итог с её URL в `## Decisions so far` карты. Перечитайте карту перед редактированием. При прерывании укажите, какие операции завершились.
