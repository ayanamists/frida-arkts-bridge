import { counter } from '../model/Counter';

@Entry
@Component
struct Index {
  build() {
    Column({ space: 16 }) {
      Text('ArkTS Bridge Counter').fontSize(24)
      Text(`Value on page load: ${counter.read()}`).fontSize(18)
    }
    .width('100%')
    .height('100%')
    .justifyContent(FlexAlign.Center)
  }
}
