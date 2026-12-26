#include "TsneAnalysis.h"

#include <AbstractProjectManager.h>
#include <CoreInterface.h>

#include <ManiVaultStudio/StreamedPointData/Reduction.h>

#ifdef __APPLE__
    #include <OpenGL/gl3.h>
#else // __APPLE__
    #include "hdi/utils/glad/glad.h"
#endif // __APPLE__
 
#include "OffscreenBuffer.h"

#include <cassert>
#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <stdexcept>
#include <vector>

#include <QCoreApplication>
#include <QDebug>
#include <QScopeGuard>
#include <QPointer>

#include "hdi/utils/scoped_timers.h"
#include "hdi/utils/math_utils.h"

using namespace mv;

TsneWorker::TsneWorker(TsneParameters tsneParameters) :
    _currentIteration(0),
    _tsneParameters(tsneParameters),
    _knnParameters(),
    _numPoints(0),
    _numDimensions(0),
    _probabilityDistribution(),
    _hasProbabilityDistribution(false),
    _GPGPU_tSNE(),
    _CPU_tSNE(),
    _embedding(),
    _outEmbedding(),
    _offscreenBuffer(nullptr),
    _shouldStop(false),
    _parentTask(nullptr),
    _tasks(nullptr)
{
    // Offscreen buffer must be created in the UI thread because it is a QWindow, afterwards we move it
    _offscreenBuffer = new OffscreenBuffer();
}

TsneWorker::TsneWorker(TsneParameters parameters, KnnParameters knnParameters, plugin_point_streaming::StreamedPointData data, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding) :
    TsneWorker(parameters)
{
    _knnParameters = knnParameters;
    _numPoints = static_cast<uint32_t>(data.numPoints);
    _numDimensions = static_cast<uint32_t>(data.dimensions.size());
    _streamedData = std::move(data);
    _hasProbabilityDistribution = false;
    _embedding = { static_cast<uint32_t>(_tsneParameters.getNumDimensionsOutput()), _numPoints };
    if (initEmbedding)
        setInitEmbedding(*initEmbedding);
}

TsneWorker::TsneWorker(TsneParameters parameters, const std::vector<hdi::data::MapMemEff<uint32_t, float>>& probDist, uint32_t numPoints, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding) :
    TsneWorker(parameters)
{
    _probabilityDistribution    = probDist;
    _hasProbabilityDistribution = true;
    _numPoints                  = numPoints;
    _embedding                  = { static_cast<uint32_t>(_tsneParameters.getNumDimensionsOutput()), _numPoints };

    if (initEmbedding)
        setInitEmbedding(*initEmbedding);
}

TsneWorker::TsneWorker(TsneParameters parameters, std::vector<hdi::data::MapMemEff<uint32_t, float>>&& probDist, uint32_t numPoints, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding) :
    TsneWorker(parameters)
{
    _probabilityDistribution    = std::move(probDist);
    _hasProbabilityDistribution = true;
    _numPoints                  = numPoints;
    _embedding                  = { static_cast<uint32_t>(_tsneParameters.getNumDimensionsOutput()), _numPoints };
    _tsneParameters.setExaggerationFactor(4 + _numPoints / 60000.0);

    if (initEmbedding)
        setInitEmbedding(*initEmbedding);
}

TsneWorker::~TsneWorker()
{
    delete _tasks;
    delete _offscreenBuffer;
}

void TsneWorker::changeThread(QThread* targetThread)
{
    this->moveToThread(targetThread);
    
    //_task->moveToThread(targetThread);

    // Move the Offscreen buffer to the processing thread after creating it in the UI Thread
    _offscreenBuffer->moveToThread(targetThread);
    _offscreenBuffer->getContext()->moveToThread(targetThread);
}

void TsneWorker::resetThread()
{
    changeThread(QCoreApplication::instance()->thread());
}

int TsneWorker::getNumIterations() const
{
    return _currentIteration + 1;
}

void TsneWorker::setParentTask(mv::Task* parentTask)
{
    _parentTask = parentTask;

    createTasks();
}

void TsneWorker::setInitEmbedding(const hdi::data::Embedding<float>::scalar_vector_type& initEmbedding)
{
    assert(initEmbedding.size() == _embedding.numDataPoints() * _embedding.numDimensions());
    _embedding.getContainer() = initEmbedding;
    _tsneParameters.setPresetEmbedding(true);
}

void TsneWorker::setCurrentIteration(int currentIteration)
{
    if(currentIteration < 0)
        return;
    
    _currentIteration = currentIteration;

    // we do not want to reapeat the exageration phase when continuing the gradient descent
    if (_currentIteration > (_tsneParameters.getExaggerationIter() + _tsneParameters.getExponentialDecayIter()))
    {
        _tsneParameters.setExaggerationFactor(1);
        _tsneParameters.setExaggerationIter(0);
        _tsneParameters.setExponentialDecayIter(0);
    }
    else if (_currentIteration > _tsneParameters.getExaggerationIter())
    {
        double decay = 1. - double(_currentIteration - _tsneParameters.getExaggerationIter()) / _tsneParameters.getExponentialDecayIter();
        _tsneParameters.setExaggerationFactor( 1 + (_tsneParameters.getExaggerationFactor() - 1) * decay );
    }
}

void TsneWorker::createTasks()
{
    // Task owns timers that must stay on the GUI thread. Its setters queue
    // worker updates. Destroy these tasks on the GUI thread after joining.
    _tasks = new TsneWorkerTasks(nullptr, _parentTask);
}

hdi::dr::TsneParameters TsneWorker::tsneParameters()
{
    hdi::dr::TsneParameters tsneParameters;

    tsneParameters._embedding_dimensionality    = _tsneParameters.getNumDimensionsOutput();
    tsneParameters._mom_switching_iter          = _tsneParameters.getExaggerationIter();
    tsneParameters._remove_exaggeration_iter    = _tsneParameters.getExaggerationIter();
    tsneParameters._exaggeration_factor         = _tsneParameters.getExaggerationFactor();
    tsneParameters._exponential_decay_iter      = _tsneParameters.getExponentialDecayIter();
    tsneParameters._presetEmbedding             = _tsneParameters.getPresetEmbedding();

    return tsneParameters;
}

hdi::dr::HDJointProbabilityGenerator<float>::Parameters TsneWorker::probGenParameters()
{
    hdi::dr::HDJointProbabilityGenerator<float>::Parameters probGenParams;

    probGenParams._perplexity               = _tsneParameters.getPerplexity();
    probGenParams._perplexity_multiplier    = 3;
    probGenParams._num_trees                = _knnParameters.getAnnoyNumTrees();
    probGenParams._num_checks               = _knnParameters.getAnnoyNumChecks();
    probGenParams._aknn_algorithmP1         = _knnParameters.getHNSWm();
    probGenParams._aknn_algorithmP2         = _knnParameters.getHNSWef();
    probGenParams._aknn_algorithm           = _knnParameters.getKnnAlgorithm();
    probGenParams._aknn_metric              = _knnParameters.getKnnDistanceMetric();

    return probGenParams;
}

void TsneWorker::computeSimilarities()
{
    _tasks->getComputingSimilaritiesTask().setRunning();
    if (!_streamedData.loadBlock)
        throw std::runtime_error("t-SNE streamed input has no block loader");
    if (_numPoints == 0 || _numDimensions == 0 || _numPoints > static_cast<uint32_t>(std::numeric_limits<int>::max()))
        throw std::runtime_error("t-SNE streamed input has an unsupported point or dimension count");

    const auto params = probGenParameters();
    const auto neighborCount = static_cast<std::size_t>(params._perplexity * params._perplexity_multiplier);
    if (_numPoints <= neighborCount)
        throw std::runtime_error("t-SNE requires more points than the requested perplexity neighbor count");

    auto components = std::min<std::size_t>(_streamedData.pcaDimensions, _numDimensions);
    if (components == 0)
        throw std::runtime_error("t-SNE requires at least one selected input dimension");

    std::vector<float> reducedData;
    if (components < _numDimensions)
    {
        constexpr std::size_t maxBlockValues = 4U * 1024U * 1024U;
        const auto blockRows = std::min<std::size_t>(512, std::max<std::size_t>(1, maxBlockValues / _numDimensions));
        const auto blocksPerPass = (static_cast<std::size_t>(_numPoints) + blockRows - 1) / blockRows;
        const auto totalBlocks = 4 * blocksPerPass;
        std::size_t loadedBlocks = 0;
        auto loadBlock = [this, &loadedBlocks, totalBlocks](const std::size_t firstRow, const std::size_t rowCount, float* output) {
            if (_shouldStop)
                throw std::runtime_error("t-SNE computation cancelled");

            _streamedData.loadBlock(firstRow, rowCount, output);
            ++loadedBlocks;
            const auto fraction = static_cast<float>(loadedBlocks) / static_cast<float>(totalBlocks);
            _tasks->getComputingSimilaritiesTask().setProgress(fraction * 0.65f, "Streaming PCA reduction");
        };
        auto componentCount = components;
        const bool succeeded = mv::streamed_point_data::pcaStream(
            loadBlock, _numPoints, _numDimensions, reducedData, componentCount,
            mv::streamed_point_data::PcaAlgorithm::Covariance,
            mv::streamed_point_data::PcaNormalization::None, false);
        if (!succeeded || componentCount == 0)
            throw std::runtime_error("t-SNE streamed PCA reduction failed");
        components = componentCount;
    }
    else
    {
        if (static_cast<std::size_t>(_numPoints) > reducedData.max_size() / components)
            throw std::length_error("t-SNE input exceeds vector capacity");
        reducedData.resize(static_cast<std::size_t>(_numPoints) * components);
        constexpr std::size_t maxBlockValues = 4U * 1024U * 1024U;
        const auto blockRows = std::min<std::size_t>(512, std::max<std::size_t>(1, maxBlockValues / components));
        for (std::size_t firstRow = 0; firstRow < _numPoints; firstRow += blockRows)
        {
            if (_shouldStop)
            {
                _tasks->getComputingSimilaritiesTask().setAborted();
                return;
            }
            const auto rowCount = std::min(blockRows, static_cast<std::size_t>(_numPoints) - firstRow);
            _streamedData.loadBlock(firstRow, rowCount, reducedData.data() + firstRow * components);
            const auto fraction = static_cast<float>(firstRow + rowCount) / static_cast<float>(_numPoints);
            _tasks->getComputingSimilaritiesTask().setProgress(fraction * 0.65f, "Streaming input data");
        }
    }

    if (_shouldStop)
    {
        _tasks->getComputingSimilaritiesTask().setAborted();
        return;
    }

    _tasks->getComputingSimilaritiesTask().setProgress(0.7f, "Building approximate neighbor graph");
    _probabilityDistribution.clear();
    hdi::dr::HDJointProbabilityGenerator<float> probabilityGenerator;
    probabilityGenerator.computeJointProbabilityDistribution(
        reducedData.data(), static_cast<unsigned int>(components), _numPoints, _probabilityDistribution, params);
    _tasks->getComputingSimilaritiesTask().setProgress(1.0f, "Approximate similarities ready");
    _tasks->getComputingSimilaritiesTask().setFinished();
}
void TsneWorker::computeGradientDescent(uint32_t iterations)
{
    const int beginIteration = _currentIteration.load();
    // getNumIterations() reports the current index plus one.
    if (iterations >= static_cast<uint32_t>(std::numeric_limits<int>::max() - beginIteration))
        throw std::overflow_error("Too many t-SNE iterations");
    const int endIteration = beginIteration + static_cast<int>(iterations);

    if (_shouldStop)
        return;

    const auto updateEmbedding = [this](const TsneData& tsneData) -> void {
        copyEmbeddingOutput();
        emit embeddingUpdate(tsneData);
        };

    auto initGPUTSNE = [this]() {
        // Initialize offscreen buffer
        double t_buffer = 0.0;
        {
            hdi::utils::ScopedTimer<double> timer(t_buffer);
            _offscreenBuffer->bindContext();
        }
        qDebug() << "tSNE: Set up offscreen buffer in " << t_buffer / 1000 << " seconds.";

        if (!_GPGPU_tSNE.isInitialized())
        {
            auto params = tsneParameters();

            // In case of HSNE, the _probabilityDistribution is a non-summetric transition matrix and initialize() symmetrizes it here
            _GPGPU_tSNE.setType(hdi::dr::GradientDescentTSNETexture::GpgpuSneType::AUTO_DETECT);
            if (_hasProbabilityDistribution)
                _GPGPU_tSNE.initialize(_probabilityDistribution, &_embedding, params);
            else
                _GPGPU_tSNE.initializeWithJointProbabilityDistribution(_probabilityDistribution, &_embedding, params);

            qDebug() << "A-tSNE (GPU): Exaggeration factor: " << params._exaggeration_factor << ", exaggeration iterations: " << params._remove_exaggeration_iter << ", exaggeration decay iter: " << params._exponential_decay_iter;
        }
    };

    auto initCPUTSNE = [this]() {
        if (!_CPU_tSNE.isInitialized())
        {
            auto params = tsneParameters();

            double theta = std::min(0.5, std::max(0.0, (_numPoints - 1000.0) * 0.00005));
            _CPU_tSNE.setTheta(theta);

            // In case of HSNE, the _probabilityDistribution is a non-summetric transition matrix and initialize() symmetrizes it here
            if (_hasProbabilityDistribution)
                _CPU_tSNE.initialize(_probabilityDistribution, &_embedding, params);
            else
                _CPU_tSNE.initializeWithJointProbabilityDistribution(_probabilityDistribution, &_embedding, params);

            qDebug() << "t-SNE (CPU, Barnes-Hut): Exaggeration factor: " << params._exaggeration_factor << ", exaggeration iterations: " << params._remove_exaggeration_iter << ", exaggeration decay iter: " << params._exponential_decay_iter << ", theta: " << theta;
        }
    };

    auto initTSNE = [this, initGPUTSNE, initCPUTSNE, updateEmbedding]() {
        double t_init = 0.0;
        {
            hdi::utils::ScopedTimer<double> timer(t_init);

            if (_tsneParameters.getGradientDescentType() == GradientDescentType::GPU)
                initGPUTSNE();
            else
                initCPUTSNE();

            updateEmbedding(_outEmbedding);
        }
        qDebug() << "tSNE: Init t-SNE " << t_init / 1000 << " seconds.";
    };

    auto singleTSNEIteration = [this]() {
        if (_tsneParameters.getGradientDescentType() == GradientDescentType::GPU)
            _GPGPU_tSNE.doAnIteration();
        else
            _CPU_tSNE.doAnIteration();
    };

    _tasks->getInitializeTsneTask().setRunning();
    const auto releaseContext = qScopeGuard([this]() {
        if (_tsneParameters.getGradientDescentType() == GradientDescentType::GPU)
            _offscreenBuffer->releaseContext();
    });
    initTSNE();
    _tasks->getInitializeTsneTask().setFinished();
    _canContinue = true;

    double elapsed = 0;
    double t_grad = 0;
    {
        qDebug() << "tSNE: Computing " << endIteration - beginIteration << " gradient descent iterations...";

        _tasks->getComputeGradientDescentTask().setRunning();
        _tasks->getComputeGradientDescentTask().setSubtasks(iterations);

        int currentStepIndex = 0;

        // Performs gradient descent for every iteration
        for (int iteration = beginIteration; iteration < endIteration && !_shouldStop; ++iteration) {

            _tasks->getComputeGradientDescentTask().setSubtaskStarted(currentStepIndex);

            hdi::utils::ScopedTimer<double> timer(t_grad);

            // Perform t-SNE iteration
            singleTSNEIteration();

            _currentIteration.store(iteration + 1);
            if (iteration > 0 && _tsneParameters.getUpdateCore() > 0 && iteration % _tsneParameters.getUpdateCore() == 0)
                updateEmbedding(_outEmbedding);

            if (t_grad > 1000)
                qDebug() << "Time: " << t_grad;

            elapsed += t_grad;

            // React to requests to stop
            if (_shouldStop)
                break;
            
            _tasks->getComputeGradientDescentTask().setSubtaskFinished(currentStepIndex);

            currentStepIndex++;

            QCoreApplication::processEvents();
        }

        updateEmbedding(_outEmbedding);

        if (!_shouldStop)
            _tasks->getComputeGradientDescentTask().setFinished();
    }

    qDebug() << "--------------------------------------------------------------------------------";
    qDebug() << "tSNE: Finished embedding in: " << elapsed / 1000 << " seconds, with " << _currentIteration.load() << " total iterations (" << _currentIteration.load() - beginIteration << " new iterations)";
    qDebug() << "================================================================================";

}

void TsneWorker::copyEmbeddingOutput()
{
    _outEmbedding.assign(_numPoints, _tsneParameters.getNumDimensionsOutput(), _embedding.getContainer());
}

void TsneWorker::compute()
{
    connect(_parentTask, &Task::requestAbort, this, &TsneWorker::stop, Qt::DirectConnection);

    double t = 0.0;
    bool computingSimilarities = false;
    {
        hdi::utils::ScopedTimer<double> timer(t);

        try {
            if (!_hasProbabilityDistribution) {
                computingSimilarities = true;
                computeSimilarities();
                computingSimilarities = false;
            }

            computeGradientDescent(_tsneParameters.getNumIterations());
        } catch (const std::exception& error) {
            _canContinue = false;
            if (!_shouldStop)
                qWarning() << "t-SNE computation failed:" << error.what();
            if (_tasks && computingSimilarities)
                _tasks->getComputingSimilaritiesTask().setAborted();
            if (!_shouldStop)
                _parentTask->setProgressDescription(QString::fromUtf8(error.what()));
            _shouldStop = true;
        }
    }
 
    qDebug() << "t-SNE total compute time: " << t / 1000 << " seconds.";

    finishComputation();
}

void TsneWorker::continueComputation(uint32_t iterations)
{
    _tasks->getInitializeOffScreenBufferTask().setEnabled(false);
    _tasks->getComputingSimilaritiesTask().setEnabled(false);
    _tasks->getInitializeTsneTask().setEnabled(false);

    try {
        computeGradientDescent(iterations);
    } catch (const std::exception& error) {
        _canContinue = false;
        _parentTask->setProgressDescription(QString::fromUtf8(error.what()));
        _shouldStop = true;
    }

    finishComputation();
}

void TsneWorker::finishComputation()
{
    const bool stopped = _shouldStop.load();
    if (stopped) {
        _tasks->getComputeGradientDescentTask().setAborted();
        _parentTask->setAborted();
    } else {
        _parentTask->setFinished();
    }

    resetThread();
    if (stopped)
        emit aborted();
    else
        emit finished();
}

void TsneWorker::stop()
{
    _shouldStop = true;
}

TsneAnalysis::TsneAnalysis() :
    _tsneWorker(nullptr),
    _task(nullptr)
{
    qRegisterMetaType<TsneData>();
    connect(&mv::projects(), &mv::AbstractProjectManager::projectAboutToBeCreated, this, [this]() {
        deleteWorker();
        _task = nullptr;
    });
}

TsneAnalysis::~TsneAnalysis()
{
    deleteWorker();
}

void TsneAnalysis::deleteWorker()
{
    if (!_tsneWorker)
        return;

    _tsneWorker->stop();
    _workerThread.quit();
    _workerThread.wait();
    delete _tsneWorker;
    _tsneWorker = nullptr;
}

void TsneAnalysis::startComputation(TsneParameters parameters, const std::vector<hdi::data::MapMemEff<uint32_t, float>>& probDist, uint32_t numPoints, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding, int previousIterations)
{
    deleteWorker();

    _tsneWorker = new TsneWorker(parameters, probDist, numPoints, initEmbedding);

    if (previousIterations >= 0)
        _tsneWorker->setCurrentIteration(previousIterations);

    startComputation();
}

void TsneAnalysis::startComputation(TsneParameters parameters, std::vector<hdi::data::MapMemEff<uint32_t, float>>&& probDist, uint32_t numPoints, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding, int previousIterations)
{
    deleteWorker();

    _tsneWorker = new TsneWorker(parameters, std::move(probDist), numPoints, initEmbedding);

    if (previousIterations >= 0)
        _tsneWorker->setCurrentIteration(previousIterations);

    startComputation();
}

void TsneAnalysis::startComputation(TsneParameters parameters, KnnParameters knnParameters, plugin_point_streaming::StreamedPointData data, const hdi::data::Embedding<float>::scalar_vector_type* initEmbedding)
{
    deleteWorker();
    _tsneWorker = new TsneWorker(parameters, knnParameters, std::move(data), initEmbedding);
    startComputation();
}

void TsneAnalysis::continueComputation(int iterations)
{
    if (iterations <= 0 || !canContinue() || _tsneWorker->thread() != QThread::currentThread())
        return;

    _tsneWorker->prepareContinuation();
    _tsneWorker->changeThread(&_workerThread);

    emit continueWorker(iterations);
}

void TsneAnalysis::stopComputation()
{
    emit stopWorker();
}

void TsneAnalysis::setTask(mv::Task* task)
{
    assert(task);
    if (_task != task)
        deleteWorker();
    _task = task;
}

void TsneAnalysis::releaseTask(mv::Task* task)
{
    // Dataset removal must join the worker before its parent task disappears.
    if (_task != task)
        return;

    deleteWorker();
    _task = nullptr;
}

void TsneAnalysis::setInitEmbedding(const hdi::data::Embedding<float>::scalar_vector_type& initEmbedding)
{
    if (_tsneWorker)
        _tsneWorker->setInitEmbedding(initEmbedding);
}

void TsneAnalysis::startComputation()
{
    _tsneWorker->setParentTask(_task);

    _tsneWorker->getOffscreenBuffer().initialize();
    _tsneWorker->changeThread(&_workerThread);
    
    // Even if quit precedes delivery of startWorker, return the GL context
    // and worker to the owning thread before destruction.
    connect(&_workerThread, &QThread::finished, _tsneWorker, [this]() {
        if (_tsneWorker->thread() == QThread::currentThread())
            _tsneWorker->changeThread(thread());
    }, Qt::DirectConnection);

    // To-Worker signals
    connect(this, &TsneAnalysis::startWorker, _tsneWorker, &TsneWorker::compute);
    connect(this, &TsneAnalysis::continueWorker, _tsneWorker, &TsneWorker::continueComputation);
    connect(this, &TsneAnalysis::stopWorker, _tsneWorker, &TsneWorker::stop, Qt::DirectConnection);

    // A replacement run may start before queued updates from the old worker arrive.
    const QPointer<TsneWorker> worker(_tsneWorker);
    connect(_tsneWorker, &TsneWorker::embeddingUpdate, this, [this, worker](const TsneData& data) {
        if (worker)
            emit embeddingUpdate(data);
    });
    connect(_tsneWorker, &TsneWorker::finished, this, [this, worker]() {
        if (worker)
            emit finished();
    });
    connect(_tsneWorker, &TsneWorker::aborted, this, [this, worker]() {
        if (worker)
            emit aborted();
    });

    _workerThread.start();

    emit startWorker();
    emit started();
}

TsneWorkerTasks::TsneWorkerTasks(QObject* parent, mv::Task* parentTask) :
    QObject(parent),
    _initializeOffScreenBufferTask(this, "Initialize off-screen GPGPU buffer", Task::GuiScopes{ Task::GuiScope::DataHierarchy }, Task::Status::Idle),
    _computingSimilaritiesTask(this, "Compute similarities", Task::GuiScopes{ Task::GuiScope::DataHierarchy }, Task::Status::Idle),
    _initializeTsneTask(this, "Initialize TSNE", Task::GuiScopes{ Task::GuiScope::DataHierarchy }, Task::Status::Idle),
    _computeGradientDescentTask(this, "Compute gradient descent", Task::GuiScopes{ Task::GuiScope::DataHierarchy }, Task::Status::Idle)
{
    _initializeOffScreenBufferTask.setParentTask(parentTask);
    _computingSimilaritiesTask.setParentTask(parentTask);
    _initializeTsneTask.setParentTask(parentTask);
    _computeGradientDescentTask.setParentTask(parentTask);

    _computeGradientDescentTask.setWeight(20.f);
    _computeGradientDescentTask.setSubtaskNamePrefix("Compute gradient descent step");

    /*
    _initializeOffScreenBufferTask.moveToThread(targetThread);
    _computingSimilaritiesTask.moveToThread(targetThread);
    _initializeTsneTask.moveToThread(targetThread);
    _computeGradientDescentTask.moveToThread(targetThread);
    */
}
