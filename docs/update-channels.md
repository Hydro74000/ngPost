# Canaux de mise à jour : stable, unstable, preview

| Canal | Branche | Tag publié | Contenu |
| --- | --- | --- | --- |
| stable | `master` | `vX.Y` | versions terminées |
| unstable | `devel` | `vX.Y-unstable.DATE.RUN.SHA` | la prochaine version, en préparation |
| preview | `devel-preview` | `vX.Y-preview_DATE.RUN.SHA` | ce qui est en avance sur `devel` |

Chaque envoi sur une de ces branches passe par « Build and Release »
(`release.yml`), qui publie si tous les tests passent.

## Règles de publication

1. `devel-preview` contient toujours `devel` : on y fusionne `devel`, jamais
   l'inverse tant que son contenu n'est pas destiné à l'unstable.
2. Chaque branche porte sa `VERSION`, en avance sur la dernière stable (la CI
   refuse de publier sinon). Celle de `devel-preview` peut être plus haute.
3. Le mot après le numéro, `preview`, fait le canal. Toute autre préversion
   est une unstable. Il est suivi d'un « `_` », pas d'un point : les unstable
   d'avant ce choix de canal proposent toute préversion d'un numéro supérieur,
   mais ne lisent pas un tag qui en contient un. Garder ce « `_` » tant qu'il
   en reste en service.
   Elles ne lisent aussi que les dix dernières releases : ne pas laisser dix
   previews d'affilée sans une unstable ou une stable plus récente, ou supprimer
   les plus anciennes, sinon elles ne voient plus rien.
4. Les notes de chaque release portent une ligne `- History format: N`, le
   `kSchemaVersion` de l'historique. Elle est écrite par la CI et relue par
   ngPost : ne pas la retirer.
5. Une AppImage mise à jour de l'extérieur suit la dernière préversion, quel
   que soit son canal. Chaque préversion joint donc aussi l'AppImage de la
   dernière de l'autre canal et son `.zsync` (`add-other-channel-zsync.py`),
   toujours ensemble : Gear Lever s'arrête à la première release qui a le
   `.zsync` et veut y trouver l'AppImage, même si une plus ancienne l'a.

## Ce que propose ngPost

Le canal est celui dont vient le binaire, sauf choix de l'utilisateur
(`UPDATE_CHANNEL`, ou la liste à côté de « Vérifier les mises à jour »). Un
canal propose le plus récent de ses builds et des versions stables.

- **Sans changement de canal** : seulement plus récent que la version en cours.
- **Canal choisi différent de celui du binaire** : la dernière version de ce
  canal, même plus ancienne. Entre une unstable et une preview, les numéros de
  build ne disent rien l'un de l'autre.
- **Jamais une version qui n'ouvrirait plus l'historique.** ngPost compare le
  `History format` de la release à son propre schéma. Sans cette ligne, une
  version antérieure à 5.8 est refusée : 5.7 et avant n'ouvrent plus un
  historique passé en 5.8. L'utilisateur garde sa version et recevra la
  prochaine du canal.

Ce contrôle est prudent : un schéma supérieur qui laisse encore écrire les
versions plus anciennes (`compat`, voir `history-schema-evolution.md`) serait
refusé alors qu'il est lisible. À la première hausse de `kSchemaVersion`,
comparer au `compat` réel de l'historique plutôt qu'au schéma du binaire.
