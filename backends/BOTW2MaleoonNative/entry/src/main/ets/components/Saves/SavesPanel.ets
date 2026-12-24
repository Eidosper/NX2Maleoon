// The launcher's saves page: the current save slots as cards, export / import as a zip, and the local backups with
// restore. Every import and restore first backs the current saves up (SaveStore), so nothing is lost by a wrong pick.
import { common } from '@kit.AbilityKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { SaveStore, SaveSlot, SaveBackup, formatTime } from './SaveStore';
import { SaveEditor, SaveFieldValue, SaveSnapshot } from './SaveEditor';
import { badge, icon } from '../../common/Icons';
import { Ui, alpha } from '../../common/Theme';
import { GameProfile } from '../../common/GameProfile';
import { GameButton, SectionTitle } from '../../common/Widgets';
import botw from 'libbotwrecomp.so';

@Component
export struct SavesPanel {
  @State slots: SaveSlot[] = [];
  @State backups: SaveBackup[] = [];
  @State busy: boolean = false;
  @State message: string = '';
  @State failed: boolean = false;
  @State selectedSlot: number = -1;
  @State targetPick: boolean = false;
  @State editSlot: number = -1;
  @State editFields: SaveFieldValue[] = [];
  @State editVersion: number = 0;
  @State editMessage: string = '';
  @State editFailed: boolean = false;
  @State editSession: number = 0;
  @Prop cheatsOn: boolean = false;
  onChanged: () => void = () => {};

  private store(): SaveStore {
    const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
    return new SaveStore(context.filesDir, context.cacheDir);
  }

  aboutToAppear(): void { this.refresh(); }

  private refresh(): void {
    try {
      const s = this.store();
      this.slots = s.currentSlots();
      this.backups = s.backups();
      if (this.selectedSlot >= 0 && !this.slots.some((x: SaveSlot) => x.index === this.selectedSlot)) {
        this.selectedSlot = -1;
        this.targetPick = false;
      }
    } catch (e) {
      this.say('读取存档失败：' + String(e), true);
    }
    this.onChanged();
  }

  private async exportSelectedSlot(): Promise<void> {
    if (this.selectedSlot < 0 || this.busy) return;
    this.busy = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const name = await this.store().exportSlot(context, this.selectedSlot);
      this.say(name.length > 0 ? '已导出槽位 ' + this.selectedSlot + '：' + name : '已取消', false);
    } catch (e) {
      this.say('导出单槽失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.busy = false;
  }

  private duplicateSelectedTo(dst: number): void {
    if (this.selectedSlot < 0 || this.busy) return;
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再操作', true); return; }
    try {
      this.store().duplicateSlot(this.selectedSlot, dst);
      this.say('已把槽位 ' + this.selectedSlot + ' 复制到槽位 ' + dst + '（操作前的存档已自动备份）', false);
      this.selectedSlot = dst;
      this.targetPick = false;
    } catch (e) {
      this.say('复制失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.refresh();
  }

  private confirmDeleteSelected(): void {
    if (this.selectedSlot < 0 || this.busy) return;
    const index = this.selectedSlot;
    this.getUIContext().showAlertDialog({
      title: '删除槽位 ' + index + '？',
      message: '该槽位的 game_data.sav、caption 等文件会被删除。当前全部存档会先自动备份，可在下方备份列表恢复。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '删除', action: () => { this.deleteSelected(index); } }
    });
  }

  private deleteSelected(index: number): void {
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再操作', true); return; }
    try {
      this.store().deleteSlot(index);
      this.say('已删除槽位 ' + index + '（删除前已自动备份）', false);
      this.selectedSlot = -1;
      this.targetPick = false;
    } catch (e) {
      this.say('删除失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.refresh();
  }

  // ---- 应用内数值编辑（1.9.0 Switch game_data.sav） ------------------------------------------------
  private openEditor(): void {
    if (this.selectedSlot < 0 || this.busy) return;
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再编辑存档', true); return; }
    const dir = this.store().slotDir(this.selectedSlot);
    if (dir === undefined) { this.say('槽位 ' + this.selectedSlot + ' 没有 game_data.sav', true); return; }
    try {
      const snap: SaveSnapshot = SaveEditor.read(dir + '/game_data.sav');
      this.editFields = snap.fields;
      this.editSlot = this.selectedSlot;
      this.editMessage = '';
      this.editFailed = false;
      this.editSession++;
    } catch (e) {
      this.say('读取数值失败：' + ((e as Error).message ?? String(e)), true);
    }
  }

  private setEditorText(index: number, text: string): void {
    const arr: SaveFieldValue[] = this.editFields.slice();
    if (index < 0 || index >= arr.length) return;
    arr[index].text = text;
    this.editFields = arr;
  }

  private confirmEditor(): void {
    if (this.editSlot < 0 || this.busy) return;
    const slot = this.editSlot;
    this.getUIContext().showAlertDialog({
      title: '写入槽位 ' + slot + '？',
      message: '只会改动你修改的数值字段，其他字节保持不变。写入前会先自动备份全部存档；写入后需要重新进入游戏并读取该存档才生效，不能撤销当前会话。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '写入', action: () => { this.commitEditor(slot); } }
    });
  }

  private commitEditor(slot: number): void {
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再编辑存档', true); return; }
    const dir = this.store().slotDir(slot);
    if (dir === undefined) { this.say('槽位 ' + slot + ' 没有 game_data.sav', true); return; }
    this.busy = true;
    try {
      const copy = this.editFields.slice();
      const backup = this.store().backup('before-save-edit');
      if (backup.length === 0) throw new Error('自动备份未生成，已取消写入');
      const n = SaveEditor.apply(dir + '/game_data.sav', copy);
      this.editMessage = n > 0 ? ('已写入 ' + n + ' 项，需重新读取该存档生效；已备份：' + backup) : '数值没有变化，未写入（已备份：' + backup + '）';
      this.editFailed = false;
      this.say('槽位 ' + slot + '：' + this.editMessage, false);
      if (n > 0) {
        this.editSlot = -1;
        this.editFields = [];
      }
      this.refresh();
    } catch (e) {
      const msg = (e as Error).message ?? String(e);
      this.editMessage = '写入失败：' + msg;
      this.editFailed = true;
      this.say('写入失败：' + msg, true);
    }
    this.busy = false;
  }

  private say(text: string, failed: boolean): void {
    this.message = text;
    this.failed = failed;
    if (failed) hilog.error(0x4D47, 'NGSaves', '%{public}s', text);
  }

  private async exportSaves(): Promise<void> {
    this.busy = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const name = await this.store().exportZip(context);
      this.say(name.length > 0 ? '已导出：' + name : '已取消', false);
    } catch (e) {
      this.say('导出失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.busy = false;
  }

  private async importSaves(): Promise<void> {
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再导入', true); return; }
    this.busy = true;
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const n = await this.store().importZip(context);
      this.say(n < 0 ? '已取消' : '已导入 ' + n + ' 个存档位；原来的存档已备份', false);
    } catch (e) {
      this.say('导入失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.busy = false;
    this.refresh();
  }

  private confirmRestore(b: SaveBackup): void {
    this.getUIContext().showAlertDialog({
      title: '恢复这份备份？',
      message: formatTime(b.time) + '（' + b.slots + ' 个存档位）。当前的存档会先备份。',
      primaryButton: { value: '取消', action: () => {} },
      secondaryButton: { value: '恢复', action: () => { this.restore(b); } }
    });
  }

  private restore(b: SaveBackup): void {
    if (botw.isStarted()) { this.say('游戏正在运行，重新打开应用后再恢复', true); return; }
    try {
      this.store().restore(b);
      this.say('已恢复 ' + formatTime(b.time) + ' 的备份', false);
    } catch (e) {
      this.say('恢复失败：' + ((e as Error).message ?? String(e)), true);
    }
    this.refresh();
  }

  @Builder
  private slotCard(s: SaveSlot) {
    Row() {
      Image(badge('slot')).width(30).height(30).margin({ right: 10 })
      Column() {
        Text('存档位 ' + s.index).fontSize(14).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
        Text(formatTime(s.time)).fontSize(11).fontColor(Ui.text3).margin({ top: 2 })
      }.alignItems(HorizontalAlign.Start)
    }
    .padding({ left: 10, right: 14, top: 8, bottom: 8 })
    .margin({ right: 8, bottom: 8 })
    .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
    .backgroundColor(Ui.card2)
    .border({ width: this.selectedSlot === s.index ? 2 : 1, color: this.selectedSlot === s.index ? GameProfile.accent : Ui.line })
    .onClick(() => { this.selectedSlot = s.index; this.targetPick = false; })
  }

  @Builder
  private backupRow(b: SaveBackup) {
    Row() {
      Image(badge('clock')).width(26).height(26).margin({ right: 10 })
      Column() {
        Text(formatTime(b.time)).fontSize(13).fontWeight(FontWeight.Bold).fontColor(Ui.text)
        Text(b.slots + ' 个存档位').fontSize(11).fontColor(Ui.text3)
      }.alignItems(HorizontalAlign.Start).layoutWeight(1)
      Row() {
        Image(icon('restore')).width(16).height(16).fillColor('#0B1118').margin({ right: 4 })
        Text('恢复').fontSize(13).fontWeight(FontWeight.Bolder).fontColor('#0B1118')
      }
      .padding({ left: 10, right: 12, top: 6, bottom: 6 })
      .borderRadius({ topLeft: 10, bottomRight: 10, topRight: 4, bottomLeft: 4 })
      .backgroundColor(GameProfile.accent)
      .opacity(this.busy ? 0.4 : 1)
      .onClick(() => { if (!this.busy) this.confirmRestore(b); })
    }
    .width('100%')
    .padding({ top: 8, bottom: 8 })
    .border({ width: { bottom: 1 }, color: Ui.line })
  }

  build() {
    Column() {
      SectionTitle({ badgeName: 'save', title: '当前存档', note: this.slots.length > 0 ? this.slots.length + ' 个存档位' : '' })
      if (this.slots.length === 0) {
        Text('还没有存档：开始游戏并存一次档后会出现在这里').fontSize(12).fontColor(Ui.text3).margin({ bottom: 8 })
      } else {
        Flex({ wrap: FlexWrap.Wrap }) {
          ForEach(this.slots, (s: SaveSlot) => { this.slotCard(s) }, (s: SaveSlot) => String(s.index) + ':' + s.time)
        }
      }
      Row({ space: 10 }) {
        GameButton({ label: '导出存档', badgeName: 'export', active: !this.busy, onTap: () => { this.exportSaves(); } })
        GameButton({ label: '导入存档', badgeName: 'import', active: !this.busy, onTap: () => { this.importSaves(); } })
        if (this.busy) { LoadingProgress().width(26).height(26).color(GameProfile.accent) }
      }.margin({ top: 4, bottom: 6 })
      Text('导出为 zip，存到你选的位置；导入可以用本应用导出的 zip，也可以用存档管理工具导出的整套存档（含 ' +
        GameProfile.saveExample + '）。')
        .fontSize(11).fontColor(Ui.text3)
      if (this.slots.length > 0) {
        Text('点选一个槽位可使用单槽工具：导出给外部编辑器、复制到其他槽位或删除；复制/删除前会自动备份全部存档。')
          .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 6, bottom: 6 })
      }
      if (this.selectedSlot >= 0) {
        Column() {
          Row() {
            Text('槽位 ' + this.selectedSlot + ' 工具').fontSize(13).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
            Blank()
            Text('操作前自动备份').fontSize(10).fontColor(Ui.ok)
          }.width('100%')
          Row({ space: 8 }) {
            GameButton({ label: '导出此槽', badgeName: 'export', active: !this.busy, onTap: () => { this.exportSelectedSlot(); } })
            GameButton({ label: '编辑数值', badgeName: 'settings', primary: this.editSlot !== this.selectedSlot,
              active: !this.busy, onTap: () => { this.openEditor(); } })
            GameButton({ label: '复制到…', active: !this.busy, onTap: () => { this.targetPick = !this.targetPick; } })
            GameButton({ label: '删除此槽', active: !this.busy, onTap: () => { this.confirmDeleteSelected(); } })
          }.margin({ top: 6 })
          if (this.targetPick) {
            Text('选择目标槽位（同名槽位会被覆盖，操作前会先备份）：').fontSize(11).fontColor(Ui.text3).margin({ top: 6 })
            Flex({ wrap: FlexWrap.Wrap }) {
              ForEach([0, 1, 2, 3, 4, 5, 6, 7], (dst: number) => {
                if (dst !== this.selectedSlot) {
                  GameButton({ label: '→ 槽位 ' + dst, onTap: () => { this.duplicateSelectedTo(dst); } })
                    .margin({ right: 6, bottom: 6 })
                }
              }, (dst: number) => String(dst))
            }.width('100%').margin({ top: 4 })
          }
          Text('外部编辑：把导出的单槽 zip 解压，用支持 Switch 版 BOTW 的编辑器（如 Marc Robledo Save Editor、BOTW-Save-Editor-GUI）修改其中的 ' +
            this.selectedSlot + '/game_data.sav，再把包含该槽位文件夹的 zip 用上方“导入存档”写回。多人共用或来源不明的修改文件可能损坏存档；1.9.0 对第三方编辑器的兼容性需自行验证，修改前请保留备份。')
            .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 4 })
        }
        .width('100%')
        .alignItems(HorizontalAlign.Start)
        .padding({ left: 10, right: 10, top: 8, bottom: 8 })
        .margin({ top: 6, bottom: 4 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(GameProfile.accent, 0.10))
        .border({ width: 1, color: alpha(GameProfile.accent, 0.45) })
      }
      if (this.editSlot === this.selectedSlot && this.editFields.length > 0) {
        Column() {
          Row() {
            Text('编辑槽位 ' + this.editSlot + ' 数值（1.9.0 实验性）').fontSize(13).fontWeight(FontWeight.Bolder).fontColor(Ui.text)
            Blank()
            Text('写入前自动备份').fontSize(10).fontColor(Ui.ok)
          }.width('100%')
          Text('只支持 BOTW 1.9.0 Switch 存档（0x4730）；只改下方数值，不改 caption.sav、地图点位、背包结构或文件头尾。写入后进入游戏重新读取该槽位生效。')
            .fontSize(10).fontColor(Ui.text3).lineHeight(15).margin({ top: 4, bottom: 6 })
          ForEach(this.editFields, (f: SaveFieldValue, idx: number) => {
            if (f.present) {
              Row() {
                Column() {
                  Text(f.label).fontSize(12).fontColor(Ui.text2)
                  Text(f.note).fontSize(9).fontColor(Ui.text3).margin({ top: 1 })
                }.alignItems(HorizontalAlign.Start).layoutWeight(1)
                TextInput({ text: f.text })
                  .type((f.key === 'stamina' || f.key === 'current_hearts') ? InputType.NUMBER_DECIMAL : InputType.Number)
                  .width(104).height(34).fontSize(13).fontColor(Ui.text).textAlign(TextAlign.Center)
                  .backgroundColor('#222C3E').borderRadius(8).margin({ left: 8 })
                  .onChange((v: string) => { this.setEditorText(idx, v); })
              }
              .width('100%').alignItems(VerticalAlign.Center)
              .padding({ top: 5, bottom: 5 })
            }
          }, (f: SaveFieldValue) => f.key + '_' + this.editSession)
          Row({ space: 8 }) {
            GameButton({ label: '保存修改…', primary: true, active: !this.busy, onTap: () => { this.confirmEditor(); } })
            GameButton({ label: '取消', active: !this.busy, onTap: () => { this.editSlot = -1; this.editFields = []; } })
          }.margin({ top: 6 })
          if (this.editMessage.length > 0) {
            Text(this.editMessage).fontSize(11).fontWeight(FontWeight.Bold)
              .fontColor(this.editFailed ? Ui.bad : Ui.ok).margin({ top: 6 })
          }
        }
        .width('100%').alignItems(HorizontalAlign.Start)
        .padding({ left: 12, right: 12, top: 10, bottom: 10 }).margin({ top: 6, bottom: 4 })
        .borderRadius({ topLeft: 14, bottomRight: 14, topRight: 6, bottomLeft: 6 })
        .backgroundColor(alpha(Ui.card2, 0.9)).border({ width: 1, color: alpha(GameProfile.accent, 0.65) })
      }
      if (this.message.length > 0) {
        Text(this.message).fontSize(12).fontWeight(FontWeight.Bold).fontColor(this.failed ? Ui.bad : Ui.ok).margin({ top: 6 })
      }
      SectionTitle({ badgeName: 'restore', title: '自动备份', note: '保留最近 10 份' }).margin({ top: 14 })
      Text('每次开始游戏前、导入和恢复前都会自动备份。').fontSize(11).fontColor(Ui.text3).margin({ bottom: 4 })
      Scroll() {
        Column() {
          if (this.backups.length === 0) {
            Text('还没有备份').fontSize(13).fontColor(Ui.text3)
          }
          ForEach(this.backups, (b: SaveBackup) => { this.backupRow(b) }, (b: SaveBackup) => b.name)
        }.width('100%').alignItems(HorizontalAlign.Start)
      }.layoutWeight(1).scrollBar(BarState.Off).align(Alignment.Top).edgeEffect(EdgeEffect.Spring)
    }
    .width('100%').height('100%')
    .alignItems(HorizontalAlign.Start)
  }
}
